// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/dirty_diff.h"

#if defined(_WIN32)

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <d3dcompiler.h>

namespace blackwall::gpu {
namespace {

constexpr uint32_t kParamsRootParameter = 3;
constexpr uint32_t kParamDwords = 4;

// The program: one thread per page, one atomic append per page that differs. A
// page that differs is reported once and its thread stops walking it, which is
// what keeps a buffer that changed everywhere from being read twice.
const char* kDiffSource = R"(
    RWByteAddressBuffer Report : register(u0);
    ByteAddressBuffer Snapshot : register(t0);
    ByteAddressBuffer Current : register(t1);

    cbuffer Params : register(b0) {
        uint PageDwords;   // the dwords of one page
        uint PageCount;    // the pages this dispatch covers
        uint PageBase;     // the page this dispatch starts at
        uint Unused;
    };

    [numthreads(64, 1, 1)]
    void main(uint3 tid : SV_DispatchThreadID) {
        if (tid.x >= PageCount) {
            return;
        }
        uint first = (PageBase + tid.x) * PageDwords;
        for (uint i = 0; i < PageDwords; ++i) {
            uint byte_offset = (first + i) * 4u;
            if (Snapshot.Load(byte_offset) != Current.Load(byte_offset)) {
                uint slot;
                Report.InterlockedAdd(0u, 1u, slot);
                Report.Store(4u + slot * 4u, PageBase + tid.x);
                return;
            }
        }
    }
)";

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// A buffer resource of `bytes` bytes on `heap` in `state`.
ID3D12Resource* CreateBuffer(ID3D12Device* device,
                            D3D12_HEAP_TYPE heap,
                            uint64_t bytes,
                            D3D12_RESOURCE_FLAGS flags,
                            D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = AlignUp(bytes, 512);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* resource = nullptr;
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                              IID_PPV_ARGS(&resource)))) {
        return nullptr;
    }
    return resource;
}

void Transition(ID3D12GraphicsCommandList* list,
               ID3D12Resource* resource,
               D3D12_RESOURCE_STATES before,
               D3D12_RESOURCE_STATES after) {
    if (!list || !resource || before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

}  // namespace

GpuPageDiffer::~GpuPageDiffer() {
    Release();
}

void GpuPageDiffer::Release() {
    if (list_) list_->Release();
    if (alloc_) alloc_->Release();
    if (fence_) fence_->Release();
    if (zeroes_) zeroes_->Release();
    if (report_readback_) report_readback_->Release();
    if (report_) report_->Release();
    if (snapshot_) snapshot_->Release();
    if (pso_) pso_->Release();
    if (root_sig_) root_sig_->Release();
    if (device_) device_->Release();
    list_ = nullptr;
    alloc_ = nullptr;
    fence_ = nullptr;
    zeroes_ = nullptr;
    report_readback_ = nullptr;
    report_ = nullptr;
    snapshot_ = nullptr;
    pso_ = nullptr;
    root_sig_ = nullptr;
    device_ = nullptr;
    ready_ = false;
    recorded_ = false;
    fence_value_ = 0;
    snapshot_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
}

uint64_t GpuPageDiffer::ReportBytes() const {
    // The report is copied to its readback as whole 512-byte rows: the bytes past
    // the last index are never read, and a copy is held to the alignment the
    // buffers were created with.
    const uint64_t bytes = static_cast<uint64_t>(plan_.pages) * 4u + kDirtyDiffReportHeaderBytes;
    return AlignUp(bytes, 512);
}

Status GpuPageDiffer::Initialize(ID3D12Device* device, uint64_t bytes, uint64_t page_bytes) {
    if (!device) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass needs a device");
    }
    if (ready_ && device_ == device && bytes_ == bytes && page_bytes == plan_.page_bytes) {
        return Status::Ok();
    }
    Release();
    DirtyDiffPlan plan;
    Status plan_status = PlanDirtyDiff(bytes, page_bytes, kDirtyDiffMinBytes,
                                       kDirtyDiffMaxReportPages, plan);
    if (!plan_status.ok()) {
        return plan_status;
    }
    if (plan.pages == 0) {
        // Nothing to compare: a buffer of no bytes has no dirty page. The caller
        // is told so rather than given a device object it never uses.
        return Status::Error(StatusCode::InvalidArgument, "A diff pass compares a buffer of bytes");
    }
    if (!plan.use_gpu) {
        return Status::Error(StatusCode::InvalidArgument,
                             "The buffer is below the size a pass is worth running for");
    }

    // The root signature: two buffer SRVs, one buffer UAV, and the four dwords
    // that describe the dispatch.
    D3D12_ROOT_PARAMETER params[4] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 1;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 0;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[kParamsRootParameter].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[kParamsRootParameter].Constants.ShaderRegister = 0;
    params[kParamsRootParameter].Constants.RegisterSpace = 0;
    params[kParamsRootParameter].Constants.Num32BitValues = kParamDwords;
    params[kParamsRootParameter].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
    rs_desc.NumParameters = 4;
    rs_desc.pParameters = params;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* signature = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature,
                                            &error);
    if (FAILED(hr) || !signature) {
        if (error) error->Release();
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's root signature failed");
    }
    hr = device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                     IID_PPV_ARGS(&root_sig_));
    signature->Release();
    if (FAILED(hr) || !root_sig_) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's root signature failed");
    }

    ID3DBlob* code = nullptr;
    hr = D3DCompile(kDiffSource, std::strlen(kDiffSource), "blackwall_dirty_diff", nullptr, nullptr,
                    "main", "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
    if (FAILED(hr) || !code) {
        const char* text = error ? static_cast<const char*>(error->GetBufferPointer()) : "unknown";
        Status failed = Status::Error(StatusCode::InvalidArgument,
                                     std::string("The diff pass did not compile: ") + text);
        if (error) error->Release();
        return failed;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {};
    pso_desc.pRootSignature = root_sig_;
    pso_desc.CS.pShaderBytecode = code->GetBufferPointer();
    pso_desc.CS.BytecodeLength = code->GetBufferSize();
    hr = device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso_));
    code->Release();
    if (error) error->Release();
    if (FAILED(hr) || !pso_) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's pipeline failed");
    }

    // The plan is what every buffer below is sized from, and ReportBytes() reads
    // it, so it is stored before the first of them is created.
    plan_ = plan;
    bytes_ = bytes;
    const uint64_t snapshot_bytes = plan.pages * plan.page_bytes;
    snapshot_ = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, snapshot_bytes,
                             D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    report_ = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, ReportBytes(),
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON);
    report_readback_ = CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, ReportBytes(),
                                    D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_COMMON);
    zeroes_ = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, ReportBytes(),
                           D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped = nullptr;
    if (!snapshot_ || !report_ || !report_readback_ || !zeroes_ ||
        FAILED(zeroes_->Map(0, nullptr, &mapped)) || !mapped) {
        Release();
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's buffers failed");
    }
    std::memset(mapped, 0, static_cast<size_t>(ReportBytes()));
    zeroes_->Unmap(0, nullptr);

    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&alloc_))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_, nullptr,
                                         IID_PPV_ARGS(&list_))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        Release();
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's command objects failed");
    }

    device->AddRef();
    device_ = device;
    snapshot_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    recorded_ = false;
    ready_ = true;
    return Status::Ok();
}

Status GpuPageDiffer::SnapshotFrom(ID3D12CommandQueue* queue, const void* bytes, uint64_t size) {
    if (!ready_) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass is not built");
    }
    if (!queue || !bytes || size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "A snapshot needs a queue and bytes");
    }
    const uint64_t limit = plan_.pages * plan_.page_bytes;
    const uint64_t wanted = size < limit ? size : limit;
    // The staging buffer holds the whole snapshot, not just the caller's bytes:
    // the pages past them are zeroed, so a page the caller never wrote compares
    // equal to a page that holds nothing.
    ID3D12Resource* staging = CreateBuffer(device_, D3D12_HEAP_TYPE_UPLOAD, limit,
                                           D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!staging) {
        return Status::Error(StatusCode::InvalidArgument, "The snapshot's staging buffer failed");
    }
    void* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, &mapped)) || !mapped) {
        staging->Release();
        return Status::Error(StatusCode::InvalidArgument, "The snapshot's staging buffer failed");
    }
    std::memcpy(mapped, bytes, static_cast<size_t>(wanted));
    // The bytes past the caller's are zero on both sides of the pass, so a page
    // that was never written compares equal to a page that holds nothing.
    std::memset(static_cast<uint8_t*>(mapped) + wanted, 0, static_cast<size_t>(limit - wanted));
    staging->Unmap(0, nullptr);

    if (recorded_) {
        if (FAILED(alloc_->Reset()) || FAILED(list_->Reset(alloc_, nullptr))) {
            staging->Release();
            return Status::Error(StatusCode::InvalidArgument, "The diff pass's list did not reset");
        }
    }
    Transition(list_, snapshot_, snapshot_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyBufferRegion(snapshot_, 0, staging, 0, limit);
    Transition(list_, snapshot_, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    snapshot_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (FAILED(list_->Close())) {
        staging->Release();
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's list did not close");
    }
    recorded_ = true;
    ID3D12CommandList* lists[] = {list_};
    queue->ExecuteCommandLists(1, lists);
    const uint64_t value = ++fence_value_;
    if (FAILED(queue->Signal(fence_, value))) {
        staging->Release();
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's fence did not signal");
    }
    if (fence_->GetCompletedValue() < value) {
        fence_->SetEventOnCompletion(value, nullptr);
    }
    staging->Release();
    ++stats_.snapshot_uploads;
    return Status::Ok();
}

Status GpuPageDiffer::Diff(ID3D12CommandQueue* queue,
                          ID3D12Resource* current,
                          D3D12_RESOURCE_STATES current_state,
                          std::vector<DirtyRange>& out) {
    out.clear();
    if (!ready_) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass is not built");
    }
    if (!queue || !current) {
        return Status::Error(StatusCode::InvalidArgument, "A diff needs a queue and a resource");
    }
    if (recorded_) {
        if (FAILED(alloc_->Reset()) || FAILED(list_->Reset(alloc_, nullptr))) {
            return Status::Error(StatusCode::InvalidArgument, "The diff pass's list did not reset");
        }
    }
    ID3D12GraphicsCommandList* list = list_;

    Transition(list, current, current_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(list, snapshot_, snapshot_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // The report starts as a count of nothing: the pass appends what it finds,
    // and a buffer nothing changed has no index at all.
    Transition(list, report_, report_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(report_, 0, zeroes_, 0, ReportBytes());
    Transition(list, report_, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    report_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    list->SetComputeRootSignature(root_sig_);
    list->SetPipelineState(pso_);
    list->SetComputeRootShaderResourceView(0, snapshot_->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(1, current->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(2, report_->GetGPUVirtualAddress());
    const uint32_t page_dwords = static_cast<uint32_t>(plan_.page_bytes / 4u);
    uint64_t remaining = plan_.pages;
    uint64_t first_page = 0;
    while (remaining != 0) {
        const uint64_t pages_this_dispatch =
            remaining < static_cast<uint64_t>(kDirtyDiffMaxGroups) * plan_.pages_per_group
                ? remaining
                : static_cast<uint64_t>(kDirtyDiffMaxGroups) * plan_.pages_per_group;
        const uint32_t params[kParamDwords] = {
            page_dwords,
            static_cast<uint32_t>(pages_this_dispatch),
            static_cast<uint32_t>(first_page),
            0u,
        };
        list->SetComputeRoot32BitConstants(kParamsRootParameter, kParamDwords, params, 0);
        const uint32_t groups =
            static_cast<uint32_t>((pages_this_dispatch + plan_.pages_per_group - 1) /
                                  plan_.pages_per_group);
        list->Dispatch(groups, 1, 1);
        first_page += pages_this_dispatch;
        remaining -= pages_this_dispatch;
    }
    D3D12_RESOURCE_BARRIER uav = {};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav.UAV.pResource = report_;
    list->ResourceBarrier(1, &uav);

    Transition(list, report_, report_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    report_state_ = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->CopyBufferRegion(report_readback_, 0, report_, 0, ReportBytes());

    // The snapshot becomes what the pass just compared against, so the next call
    // reports only what changed afterwards.
    Transition(list, current, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(list, snapshot_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(snapshot_, 0, current, 0, AlignUp(bytes_, 512));
    Transition(list, current, D3D12_RESOURCE_STATE_COPY_SOURCE, current_state);
    Transition(list, snapshot_, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    snapshot_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition(list, report_, report_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    report_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    if (FAILED(list->Close())) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's list did not close");
    }
    recorded_ = true;
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    const uint64_t value = ++fence_value_;
    if (FAILED(queue->Signal(fence_, value))) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's fence did not signal");
    }
    if (fence_->GetCompletedValue() < value) {
        fence_->SetEventOnCompletion(value, nullptr);
    }

    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(ReportBytes())};
    if (FAILED(report_readback_->Map(0, &read_range, &mapped)) || !mapped) {
        return Status::Error(StatusCode::InvalidArgument, "The diff pass's report did not map");
    }
    const auto* words = static_cast<const uint32_t*>(mapped);
    uint64_t count = words[0];
    if (count > plan_.pages) {
        count = plan_.pages;
    }
    std::vector<uint64_t> pages;
    pages.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count; ++i) {
        // The count is the first dword, then one page index per page the pass
        // reported.
        const uint64_t page = words[i + 1];
        if (page >= plan_.pages) {
            continue;
        }
        pages.push_back(page);
    }
    const D3D12_RANGE no_write{0, 0};
    report_readback_->Unmap(0, &no_write);
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (uint64_t page : pages) {
        DirtyRange range;
        range.offset = page * plan_.page_bytes;
        const uint64_t remaining_bytes = bytes_ - range.offset;
        range.size = remaining_bytes < plan_.page_bytes ? remaining_bytes : plan_.page_bytes;
        if (range.size == 0) {
            continue;
        }
        if (!out.empty() && out.back().offset + out.back().size == range.offset) {
            out.back().size += range.size;
            continue;
        }
        out.push_back(range);
    }
    ++stats_.passes;
    stats_.compared_bytes += plan_.compare_bytes;
    stats_.reported_pages += out.size();
    ++stats_.snapshot_updates;
    return Status::Ok();
}

}  // namespace blackwall::gpu

#endif  // _WIN32
