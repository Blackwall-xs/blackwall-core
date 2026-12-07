// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F10 - the compute pass that finds the pages of a shadow a shader changed.
//
// A buffer the title may write from both sides is kept twice: the CPU's copy,
// which is what the title's own code reads, and the host resource, which is what
// a shader sees. Finding the pages the GPU changed by comparing those two copies
// on the CPU is a walk over both of them, which for a large buffer is the most
// expensive thing a frame does after the draw calls themselves.
//
// This pass does the same comparison on the GPU. One thread compares one page of
// the snapshot against the same page of the live resource, and the index of every
// page that differs is appended to a report buffer with an atomic count. The CPU
// then reads a count and a list of page indices - a handful of bytes - instead of
// two copies of the buffer. `blackwall::gpu::PlanDirtyDiff` (coherence.h) says
// when that trade is worth making and how big the dispatch is.
//
// The program is SM 5.1 DXBC compiled from HLSL when the pass is built, which is
// what a link of this tree can count on: `src/shims/d3d12_indirect_gpu.h` has to
// assemble its program as DXIL because it runs inside a title's `ExecuteIndirect`,
// while this one is recorded by the runner's own list and is free to be compiled
// where it runs.

#if defined(_WIN32)

#include <cstdint>
#include <vector>

#include <d3d12.h>

#include "blackwall/core/status.h"
#include "blackwall/gpu/coherence.h"

namespace blackwall::gpu {

// The bytes of the report buffer a pass with no page to report still writes: the
// count alone.
inline constexpr uint64_t kDirtyDiffReportHeaderBytes = 4;

class GpuPageDiffer {
public:
    GpuPageDiffer() = default;
    ~GpuPageDiffer();
    GpuPageDiffer(const GpuPageDiffer&) = delete;
    GpuPageDiffer& operator=(const GpuPageDiffer&) = delete;

    // Builds the pass, the root signature and the buffers it reports through for
    // a buffer of `bytes` bytes cut into `page_bytes` pages. The device is held
    // until the differ is destroyed. A second call with the same size rebuilds
    // nothing.
    Status Initialize(ID3D12Device* device, uint64_t bytes, uint64_t page_bytes);

    bool initialized() const { return ready_; }
    uint64_t bytes() const { return bytes_; }
    uint64_t page_bytes() const { return plan_.page_bytes; }
    const DirtyDiffPlan& plan() const { return plan_; }

    // The bytes the pass compares against: what the CPU's copy holds now. Called
    // once before the first `Diff`, and again after a writeback has made both
    // sides equal. The copy runs on `queue` and is waited for before this returns.
    Status SnapshotFrom(ID3D12CommandQueue* queue, const void* bytes, uint64_t size);

    // The pages of `current` that differ from the snapshot, in order and without
    // overlaps. `current` is left in `current_state`, which is what the caller's
    // own tracking says it is; the snapshot is left holding `current`'s bytes, so
    // the next call reports only what changed after this one.
    Status Diff(ID3D12CommandQueue* queue,
                ID3D12Resource* current,
                D3D12_RESOURCE_STATES current_state,
                std::vector<DirtyRange>& out);

    struct Stats {
        uint64_t passes = 0;
        uint64_t compared_bytes = 0;
        uint64_t reported_pages = 0;
        uint64_t snapshot_uploads = 0;
        uint64_t snapshot_updates = 0;
    };

    Stats GetStats() const { return stats_; }

private:
    void Release();
    // The amount of the report buffer the readback covers: the count and one
    // index per page.
    uint64_t ReportBytes() const;

    ID3D12Device* device_ = nullptr;
    ID3D12RootSignature* root_sig_ = nullptr;
    ID3D12PipelineState* pso_ = nullptr;
    ID3D12Resource* snapshot_ = nullptr;
    ID3D12Resource* report_ = nullptr;
    ID3D12Resource* report_readback_ = nullptr;
    ID3D12Resource* zeroes_ = nullptr;
    ID3D12CommandAllocator* alloc_ = nullptr;
    ID3D12GraphicsCommandList* list_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    uint64_t fence_value_ = 0;
    bool recorded_ = false;
    // The states the pass's own buffers are in, kept exactly as the host tracks
    // them. A buffer is created in `COMMON`, which is the state the host accepts
    // as "not known yet" and promotes on the first transition.
    D3D12_RESOURCE_STATES snapshot_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES report_state_ = D3D12_RESOURCE_STATE_COMMON;
    bool ready_ = false;
    uint64_t bytes_ = 0;
    DirtyDiffPlan plan_;
    Stats stats_;
};

}  // namespace blackwall::gpu

#endif  // _WIN32
