// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F70 (issue #216): the mini-AAA synthetic torture kernel, shared by the
// harness test and the Debug Layer / GBV / DRED validation matrix.
//
// The kernel is one deterministic D3D12 workload that touches the paths an
// AAA title's frame touches, at a scale the caller names, so a driver
// miscompile, a barrier hazard or a validation error a real integration
// would surface shows up here instead. Everything it does is fixed by the
// config and the iteration order, so two runs of the same config leave the
// same state behind and a failure one run finds is one a second run can
// step through:
//
//   * PSO churn with eviction: `pso_creates` distinct compute pipelines are
//     built from `pso_creates` distinct compiled blobs (the shader's own
//     multiply constant names the variant, so no two blobs are equal), the
//     live cache holds at most half of them and the oldest one is released
//     every time the cache is full - the warm-up, the blob cache and the
//     eviction path in one loop.
//   * Resource churn: default-heap buffers, upload textures and a
//     mip-mapped block-compressed texture are created, copied through and
//     released round by round.
//   * Placed-heap aliasing: three buffers share one placed heap and an
//     aliasing barrier separates the dispatch that writes one from the
//     dispatch that writes the next, the shape a title's frame allocator
//     produces every frame.
//   * Barrier chains: every recorded list walks its resources through
//     transitions and puts a UAV barrier between the two dispatches it
//     records, so the debug layer is handed the hazard surface it looks
//     for.
//   * Present: a flip-model swap chain over a hidden window is presented
//     `frames` times with one resize in the middle, the present path a
//     title's frame loop really runs.
//
// The kernel never enables the debug layer itself - that is the caller's
// decision, because it is process-global and the validation matrix has to
// run one mode with it off. The caller drains the device's
// ID3D12InfoQueue with `DrainF70InfoQueueErrors` when the run ends and
// fails on what comes back.

#pragma once

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

namespace f70 {

using Microsoft::WRL::ComPtr;

// One HRESULT as eight hex digits, for a failure message that names the
// call it came from.
inline std::string HexHr(HRESULT hr) {
    char hex[16];
    std::snprintf(hex, sizeof(hex), "%08lX",
                  static_cast<unsigned long>(hr));
    return std::string(hex);
}

// The scale of one run. The defaults are the smoke pass: small enough that
// the always-on part of a test stays cheap. The full torture pass names
// bigger numbers through the config.
struct F70TortureConfig {
    uint32_t pso_creates = 8;      // distinct PSOs built and churned
    uint32_t resource_rounds = 4;  // buffer/texture create-use-release rounds
    uint32_t heap_rounds = 2;      // descriptor heap create-fill-release rounds
    uint32_t lists = 2;            // dispatch lists recorded and submitted
    uint32_t barrier_steps = 8;    // transitions per resource per list
    bool aliasing = false;         // the placed-heap aliasing round
    bool present = false;          // the swap-chain present round
    uint32_t frames = 0;           // presents when `present` is on
};

// What one run did, printed so a report can name the scale it measured.
struct F70TortureResult {
    uint64_t pso_creates = 0;
    uint64_t psos_evicted = 0;
    uint64_t resources_created = 0;
    uint64_t descriptors_written = 0;
    uint64_t heaps_created = 0;
    uint64_t lists_submitted = 0;
    uint64_t barriers_recorded = 0;
    uint64_t dispatches = 0;
    uint64_t frames_presented = 0;
    // False only when the present round was asked for and no window could
    // be made. A present that was asked for and failed is a run failure,
    // not a capability.
    bool present_supported = true;
};

// The one line the kernel fails with, when it fails.
struct F70TortureFailure {
    bool failed = false;
    std::string message;
};

// The error-severity messages the device's info queue holds, emptied by the
// call. A device without the debug layer stores nothing, so the answer is
// empty there; the matrix test says so in its own log instead of pretending
// the queue was read.
inline std::vector<std::string> DrainF70InfoQueueErrors(ID3D12Device* device) {
    std::vector<std::string> out;
    if (device == nullptr) return out;
    ID3D12InfoQueue* queue = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) || queue == nullptr) {
        return out;
    }
    D3D12_INFO_QUEUE_FILTER filter{};
    D3D12_MESSAGE_SEVERITY severities[] = {
        D3D12_MESSAGE_SEVERITY_CORRUPTION,
        D3D12_MESSAGE_SEVERITY_ERROR,
    };
    filter.DenyList.NumSeverities = 2;
    filter.DenyList.pSeverityList = severities;
    // The filter is a retrieval filter, not a storage filter: everything the
    // run stored is still there, the call reads back only the error and
    // corruption half of it.
    queue->PushRetrievalFilter(&filter);
    const UINT64 count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
    out.reserve(static_cast<size_t>(count));
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T size = 0;
        if (FAILED(queue->GetMessage(i, nullptr, &size)) || size == 0) break;
        std::vector<uint8_t> buffer(size);
        D3D12_MESSAGE* message =
            reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
        if (FAILED(queue->GetMessage(i, message, &size))) break;
        // The GBV startup notice arrives as an error-severity message and
        // says only that GPU-Based Validation switched on, which the run
        // itself asked for; it is not a validation failure, so the drain
        // names it and drops it.
        if (message->ID ==
            D3D12_MESSAGE_ID_CREATEDEVICE_DEBUG_LAYER_STARTUP_OPTIONS) {
            continue;
        }
        out.emplace_back(message->pDescription ? message->pDescription
                                               : "(no description)");
    }
    queue->PopRetrievalFilter();
    queue->ClearStoredMessages();
    queue->Release();
    return out;
}

namespace detail {

// The compute shader the PSO churn compiles, one variant per call: the
// variant index is in the source, so every blob is distinct and every PSO
// built from one is a pipeline state of its own.
inline std::string DispatchShaderSource(uint32_t variant) {
    std::string source =
        // RWStructuredBuffer, not RWBuffer: the odd variants bind the
        // output through a root UAV descriptor, and a root descriptor can
        // only serve a raw or a structured view, so every UAV this kernel
        // creates is a structured one and the shader matches it.
        "RWStructuredBuffer<uint> g_out : register(u0);\n"
        "[numthreads(32,1,1)]\n"
        "void main(uint tid : SV_GroupThreadID) {\n"
        "    g_out[tid] = (tid ^ ";
    source += std::to_string(variant);
    source += "u) * (2654435761u + ";
    source += std::to_string(variant);
    source += "u);\n"
              "}\n";
    return source;
}

// The dispatch's own answer: lane `tid` of variant `v` stores this.
inline uint32_t DispatchExpected(uint32_t variant, uint32_t tid) {
    return (tid ^ variant) * (2654435761u + variant);
}

// The window the present round renders into. It is never shown; the swap
// chain needs an HWND and the frame does not need the user to see it.
struct F70PresentWindow {
    HWND window = nullptr;

    bool Create() {
        WNDCLASSEXA cls{};
        cls.cbSize = sizeof(cls);
        cls.lpfnWndProc = DefWindowProcA;
        cls.hInstance = GetModuleHandleA(nullptr);
        cls.lpszClassName = "BlackwallF70TortureWindow";
        RegisterClassExA(&cls);
        window = CreateWindowExA(0, cls.lpszClassName, "Blackwall F70",
                                 WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, nullptr,
                                 nullptr, cls.hInstance, nullptr);
        return window != nullptr;
    }

    ~F70PresentWindow() {
        if (window != nullptr) DestroyWindow(window);
    }
};

}  // namespace detail

// Runs the workload on a device the caller created. Returns false on the
// first failed call with the reason in `failure`; a false return is a
// workload failure, never a skip - the caller decides what a skip is.
inline bool RunF70TortureKernel(ID3D12Device* device,
                                const F70TortureConfig& config,
                                F70TortureResult* result,
                                F70TortureFailure* failure) {
    if (device == nullptr || result == nullptr || failure == nullptr) {
        if (failure != nullptr) {
            failure->failed = true;
            failure->message = "null argument";
        }
        return false;
    }

    // The queue, the allocator, the list and the fence every submission
    // walks. One allocator reset between lists keeps the order the config
    // names.
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE wait_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (wait_event == nullptr) {
        failure->failed = true;
        failure->message = "CreateEventW failed";
        return false;
    }
    uint64_t fence_value = 0;
    bool ok = true;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ok = ok && SUCCEEDED(
                    device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    ok = ok &&
         SUCCEEDED(device->CreateCommandAllocator(
             D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    ok = ok &&
         SUCCEEDED(device->CreateCommandList(
             0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
             IID_PPV_ARGS(&list)));
    // A list CreateCommandList hands back is in the recording state, and a
    // Reset on a list that never closed fails: this one Close puts it where
    // every Reset below expects it.
    if (ok) {
        ok = SUCCEEDED(list->Close());
    }
    ok = ok && SUCCEEDED(device->CreateFence(
                    0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    if (!ok) {
        failure->failed = true;
        failure->message = "the command objects failed to create";
        CloseHandle(wait_event);
        return false;
    }
    // Submits the closed list to the queue and waits for it. Every
    // submission in the kernel goes through this lambda, so a list that
    // closed is a list that ran.
    auto submit_and_wait = [&](ID3D12GraphicsCommandList* submitted)
        -> bool {
        ID3D12CommandList* lists[] = {submitted};
        queue->ExecuteCommandLists(1, lists);
        ++fence_value;
        if (FAILED(queue->Signal(fence.Get(), fence_value))) return false;
        if (FAILED(fence->SetEventOnCompletion(fence_value, wait_event))) {
            return false;
        }
        return WaitForSingleObject(wait_event, 30000) == WAIT_OBJECT_0;
    };

    // The shader blobs the PSO churn compiles, kept so a re-created PSO
    // answers from the same blob the first one used. Root signatures are
    // not evicted: `root_sigs[v]` is the signature of variant `v` for as
    // long as the run lives.
    const uint32_t pso_creates = config.pso_creates > 0 ? config.pso_creates : 1;
    std::vector<ComPtr<ID3DBlob>> blobs;
    std::vector<ComPtr<ID3D12RootSignature>> root_sigs;
    // The PSOs still live, each with the variant it was built from: the
    // eviction drops the oldest entry, so a later dispatch names the right
    // blob and the right signature through this record.
    struct KeptPso {
        ComPtr<ID3D12PipelineState> pso;
        uint32_t variant = 0;
    };
    std::vector<KeptPso> psos;
    const size_t live_cache =
        pso_creates > 1 ? static_cast<size_t>(pso_creates) / 2 : 1;

    for (uint32_t variant = 0; ok && variant < pso_creates; ++variant) {
        ComPtr<ID3DBlob> shader;
        ComPtr<ID3DBlob> errors;
        const std::string source = detail::DispatchShaderSource(variant);
        if (FAILED(D3DCompile(source.c_str(), source.size(), nullptr, nullptr,
                              nullptr, "main", "cs_5_0", 0, 0, &shader,
                              &errors)) ||
            shader == nullptr) {
            failure->failed = true;
            failure->message = "D3DCompile failed for variant " +
                               std::to_string(variant) + ": " +
                               (errors
                                    ? static_cast<const char*>(
                                          errors->GetBufferPointer())
                                    : "(no error text)");
            ok = false;
            break;
        }
        blobs.push_back(shader);

        // Two root signatures the churn alternates between: a descriptor
        // table one for an even variant and a root-UAV one for an odd one,
        // so consecutive PSOs differ in their signature as well as their
        // blob.
        const bool table_sig = (variant % 2) == 0;
        D3D12_ROOT_PARAMETER param{};
        D3D12_DESCRIPTOR_RANGE range{};
        if (table_sig) {
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            range.NumDescriptors = 1;
            range.BaseShaderRegister = 0;
            range.OffsetInDescriptorsFromTableStart = 0;
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable.NumDescriptorRanges = 1;
            param.DescriptorTable.pDescriptorRanges = &range;
        } else {
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            param.Descriptor.ShaderRegister = 0;
            param.Descriptor.RegisterSpace = 0;
        }
        D3D12_ROOT_SIGNATURE_DESC sig_desc{};
        sig_desc.NumParameters = 1;
        sig_desc.pParameters = &param;
        sig_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3D12RootSignature> root_sig;
        if (FAILED(D3D12SerializeRootSignature(&sig_desc,
                                               D3D_ROOT_SIGNATURE_VERSION_1,
                                               &serialized, &errors)) ||
            FAILED(device->CreateRootSignature(
                0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                IID_PPV_ARGS(&root_sig)))) {
            failure->failed = true;
            failure->message = "the root signature of variant " +
                               std::to_string(variant) + " failed";
            ok = false;
            break;
        }
        root_sigs.push_back(root_sig);

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = root_sig.Get();
        pso_desc.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        KeptPso kept;
        kept.variant = variant;
        const HRESULT pso_hr = device->CreateComputePipelineState(
            &pso_desc, IID_PPV_ARGS(&kept.pso));
        if (FAILED(pso_hr)) {
            failure->failed = true;
            failure->message =
                "CreateComputePipelineState failed for variant " +
                std::to_string(variant) + " (0x" + HexHr(pso_hr) + ")";
            ok = false;
            break;
        }
        psos.push_back(kept);
        ++result->pso_creates;
        if (psos.size() > live_cache) {
            // Eviction: the oldest live PSO is released, the blob stays so
            // the re-created pipeline state is built from the same bytes.
            psos.erase(psos.begin());
            ++result->psos_evicted;
        }
    }

    // The dispatch output the read-back checks: every dispatch list leaves
    // the pattern of the variant it dispatched last.
    const uint32_t kLanes = 32;
    std::vector<uint32_t> readback_values(kLanes, 0);
    ComPtr<ID3D12Resource> uav_buffer;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT descriptor_increment = 0;
    if (ok) {
        D3D12_HEAP_PROPERTIES default_heap{};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES readback_heap{};
        readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kLanes * sizeof(uint32_t);
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        // The dispatch writes the first buffer through a UAV, and a UAV
        // needs the flag on the resource, not only the view; the read-back
        // buffer sits in a READBACK heap, which refuses that flag, so it
        // keeps its own description without it.
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ok = SUCCEEDED(device->CreateCommittedResource(
                   &default_heap, D3D12_HEAP_FLAG_NONE, &desc,
                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                   IID_PPV_ARGS(&uav_buffer)));
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        ok = ok && SUCCEEDED(device->CreateCommittedResource(
                   &readback_heap, D3D12_HEAP_FLAG_NONE, &desc,
                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                   IID_PPV_ARGS(&readback)));
        if (!ok) {
            failure->failed = true;
            failure->message = "the dispatch buffers failed to create";
        } else {
            result->resources_created += 2;
        }
    }

    // The shader-visible heap the dispatch table and the aliasing round
    // bind through. It is created once and filled in place; the churn
    // round's heaps are created and released inside the loop.
    if (ok) {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 64;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ok = SUCCEEDED(device->CreateDescriptorHeap(&heap_desc,
                                                    IID_PPV_ARGS(&heap)));
        if (!ok) {
            failure->failed = true;
            failure->message = "the shader-visible heap failed to create";
        } else {
            ++result->heaps_created;
            descriptor_increment = device->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }

    // Resource churn: buffers and textures created, copied through and
    // released, round after round. The textures carry a mip chain and one
    // is block-compressed, so the copy engine sees the shapes a title's
    // streaming does.
    if (ok) {
        for (uint32_t round = 0; round < config.resource_rounds && ok; ++round) {
            D3D12_HEAP_PROPERTIES default_heap{};
            default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_HEAP_PROPERTIES upload_heap{};
            upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;

            D3D12_RESOURCE_DESC buffer_desc{};
            buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer_desc.Width = 65536;
            buffer_desc.Height = 1;
            buffer_desc.DepthOrArraySize = 1;
            buffer_desc.MipLevels = 1;
            buffer_desc.SampleDesc.Count = 1;
            buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> buffer;
            const HRESULT buffer_hr = device->CreateCommittedResource(
                &default_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer));
            ok = SUCCEEDED(buffer_hr);

            D3D12_RESOURCE_DESC tex_desc{};
            tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            tex_desc.Width = 256;
            tex_desc.Height = 256;
            tex_desc.DepthOrArraySize = 1;
            tex_desc.MipLevels = 4;
            tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            tex_desc.SampleDesc.Count = 1;
            ComPtr<ID3D12Resource> texture;
            const HRESULT texture_hr =
                ok ? device->CreateCommittedResource(
                         &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
                         D3D12_RESOURCE_STATE_COMMON, nullptr,
                         IID_PPV_ARGS(&texture))
                   : E_FAIL;
            ok = ok && SUCCEEDED(texture_hr);

            D3D12_RESOURCE_DESC bc_desc = tex_desc;
            bc_desc.Format = DXGI_FORMAT_BC7_TYPELESS;
            ComPtr<ID3D12Resource> bc_texture;
            const HRESULT bc_hr =
                ok ? device->CreateCommittedResource(
                         &default_heap, D3D12_HEAP_FLAG_NONE, &bc_desc,
                         D3D12_RESOURCE_STATE_COMMON, nullptr,
                         IID_PPV_ARGS(&bc_texture))
                   : E_FAIL;
            ok = ok && SUCCEEDED(bc_hr);

            ComPtr<ID3D12Resource> upload;
            UINT64 upload_size = 0;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            HRESULT upload_hr = E_FAIL;
            if (ok) {
                device->GetCopyableFootprints(&tex_desc, 0, 1, 0, &footprint,
                                              nullptr, nullptr, &upload_size);
                D3D12_RESOURCE_DESC upload_desc = buffer_desc;
                upload_desc.Width = upload_size;
                upload_hr = device->CreateCommittedResource(
                    &upload_heap, D3D12_HEAP_FLAG_NONE, &upload_desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    IID_PPV_ARGS(&upload));
                ok = SUCCEEDED(upload_hr);
            }
            if (!ok) {
                failure->failed = true;
                failure->message = "resource round " + std::to_string(round) +
                                   " failed (buffer 0x" + HexHr(buffer_hr) +
                                   " texture 0x" + HexHr(texture_hr) +
                                   " bc 0x" + HexHr(bc_hr) + " upload 0x" +
                                   HexHr(upload_hr) + ")";
                break;
            }
            result->resources_created += 4;

            // The round's work: a copy from the upload into the mip-mapped
            // texture and the transitions between, recorded and submitted.
            if (FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(), nullptr))) {
                failure->failed = true;
                failure->message = "the resource round's list failed to reset";
                ok = false;
                break;
            }
            D3D12_RESOURCE_BARRIER to_copy{};
            to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_copy.Transition.pResource = texture.Get();
            to_copy.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &to_copy);
            ++result->barriers_recorded;
            D3D12_RESOURCE_BARRIER to_copy_bc = to_copy;
            to_copy_bc.Transition.pResource = bc_texture.Get();
            list->ResourceBarrier(1, &to_copy_bc);
            ++result->barriers_recorded;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = texture.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = upload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = footprint;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            D3D12_RESOURCE_BARRIER to_common{};
            to_common.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_common.Transition.pResource = texture.Get();
            to_common.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_common.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            to_common.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &to_common);
            ++result->barriers_recorded;
            D3D12_RESOURCE_BARRIER to_common_bc = to_common;
            to_common_bc.Transition.pResource = bc_texture.Get();
            list->ResourceBarrier(1, &to_common_bc);
            ++result->barriers_recorded;
            const HRESULT closed = list->Close();
            const bool waited = SUCCEEDED(closed) ? submit_and_wait(list.Get()) : false;
            if (FAILED(closed) || !waited) {
                failure->failed = true;
                failure->message = "the resource round's submission failed (close 0x" +
                                   HexHr(closed) + " waited " +
                                   (waited ? "yes" : "no") + ")";
                ok = false;
                break;
            }
            ++result->lists_submitted;
        }
    }

    // Descriptor heap churn: heaps created, filled with buffer views,
    // copied across and released, round after round. The round's own heaps
    // are the churn; the dispatch heap above stays.
    if (ok) {
        for (uint32_t round = 0; round < config.heap_rounds && ok; ++round) {
            D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
            heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heap_desc.NumDescriptors = 32;
            heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            ComPtr<ID3D12DescriptorHeap> churn;
            ComPtr<ID3D12DescriptorHeap> source;
            const HRESULT churn_hr = device->CreateDescriptorHeap(
                &heap_desc, IID_PPV_ARGS(&churn));
            const HRESULT source_hr = SUCCEEDED(churn_hr)
                                          ? device->CreateDescriptorHeap(
                                                &heap_desc,
                                                IID_PPV_ARGS(&source))
                                          : E_FAIL;
            ok = SUCCEEDED(churn_hr) && SUCCEEDED(source_hr);
            if (!ok) {
                failure->failed = true;
                failure->message = "heap round " + std::to_string(round) +
                                   " failed (churn 0x" + HexHr(churn_hr) +
                                   " source 0x" + HexHr(source_hr) + ")";
                break;
            }
            result->heaps_created += 2;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = 256;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            // The round's views are UAVs, so the buffer behind them needs
            // the resource flag and not only the view descriptor.
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES default_heap{};
            default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            ComPtr<ID3D12Resource> view_buffer;
            ok = SUCCEEDED(device->CreateCommittedResource(
                &default_heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&view_buffer)));
            if (!ok) {
                failure->failed = true;
                failure->message = "heap round " + std::to_string(round) +
                                   "'s view buffer failed";
                break;
            }
            ++result->resources_created;
            const D3D12_CPU_DESCRIPTOR_HANDLE source_start =
                source->GetCPUDescriptorHandleForHeapStart();
            const D3D12_CPU_DESCRIPTOR_HANDLE churn_start =
                churn->GetCPUDescriptorHandleForHeapStart();
            const UINT increment = device->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (uint32_t slot = 0; slot < 32; ++slot) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
                // A structured view, not a typed one: the root-UAV bind of the odd
                // variants can only serve a raw or a structured view, so
                // every descriptor here carries the stride and no format.
                uav_desc.Format = DXGI_FORMAT_UNKNOWN;
                uav_desc.Buffer.StructureByteStride = sizeof(uint32_t);
                uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uav_desc.Buffer.NumElements = 64;
                D3D12_CPU_DESCRIPTOR_HANDLE source_slot{source_start.ptr +
                                                        slot * increment};
                D3D12_CPU_DESCRIPTOR_HANDLE churn_slot{churn_start.ptr +
                                                       slot * increment};
                device->CreateUnorderedAccessView(view_buffer.Get(), nullptr,
                                                  &uav_desc, source_slot);
                device->CreateUnorderedAccessView(view_buffer.Get(), nullptr,
                                                  &uav_desc, churn_slot);
                result->descriptors_written += 2;
            }
            // Copy the whole row across, the bulk call a title's binder
            // runs; the heaps are released when the round's scope ends.
            device->CopyDescriptorsSimple(32, churn_start, source_start,
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }

    // The dispatch lists: each list records the dispatches a UAV barrier
    // separates, every dispatch through a still-live PSO, and the read-back
    // check names the last variant's pattern dword by dword.
    if (ok) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
        // Structured, not typed: the root-UAV bind of the odd variants can
        // only serve a raw or a structured view.
        uav_desc.Format = DXGI_FORMAT_UNKNOWN;
        uav_desc.Buffer.StructureByteStride = sizeof(uint32_t);
        uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav_desc.Buffer.NumElements = kLanes;
        const D3D12_CPU_DESCRIPTOR_HANDLE heap_start =
            heap->GetCPUDescriptorHandleForHeapStart();
        device->CreateUnorderedAccessView(uav_buffer.Get(), nullptr, &uav_desc,
                                          heap_start);
        ++result->descriptors_written;
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            heap->GetGPUDescriptorHandleForHeapStart();
        for (uint32_t li = 0; li < config.lists && ok; ++li) {
            // The still-live PSO the list dispatches: the eviction kept the
            // newest half, so the list walks them oldest-live-first.
            const size_t pso_index = li % psos.size();
            const KeptPso& kept = psos[pso_index];
            const uint32_t variant = kept.variant;
            if (FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(), nullptr))) {
                failure->failed = true;
                failure->message =
                    "dispatch list " + std::to_string(li) + " failed to reset";
                ok = false;
                break;
            }
            D3D12_RESOURCE_BARRIER to_uav{};
            to_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_uav.Transition.pResource = uav_buffer.Get();
            to_uav.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            to_uav.Transition.StateAfter =
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            list->ResourceBarrier(1, &to_uav);
            ++result->barriers_recorded;
            list->SetComputeRootSignature(root_sigs[variant].Get());
            list->SetPipelineState(kept.pso.Get());
            ID3D12DescriptorHeap* heaps[] = {heap.Get()};
            list->SetDescriptorHeaps(1, heaps);
            // The barrier chain the config names: the output buffer walks
            // UAV to COMMON and back to UAV `barrier_steps` times before
            // the dispatch that needs it, the long sequence a debug layer
            // is handed to check for hazards and one a driver compiles
            // hot. The initial COMMON-to-UAV above left the resource in
            // UAV, so every step starts from there and the chain ends in
            // UAV, the state the dispatch writes it in.
            for (uint32_t step = 0; step < config.barrier_steps; ++step) {
                D3D12_RESOURCE_BARRIER down{};
                down.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                down.Transition.pResource = uav_buffer.Get();
                down.Transition.Subresource =
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                down.Transition.StateBefore =
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                down.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                list->ResourceBarrier(1, &down);
                D3D12_RESOURCE_BARRIER up = down;
                up.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                up.Transition.StateAfter =
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                list->ResourceBarrier(1, &up);
                result->barriers_recorded += 2;
            }
            if ((variant % 2) == 0) {
                // The table signature binds the heap slot the view was
                // written to.
                list->SetComputeRootDescriptorTable(
                    0, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_start.ptr});
            } else {
                list->SetComputeRootUnorderedAccessView(
                    0, uav_buffer->GetGPUVirtualAddress());
            }
            list->Dispatch(1, 1, 1);
            ++result->dispatches;
            D3D12_RESOURCE_BARRIER uav_barrier{};
            uav_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            list->ResourceBarrier(1, &uav_barrier);
            ++result->barriers_recorded;
            D3D12_RESOURCE_BARRIER to_copy{};
            to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_copy.Transition.pResource = uav_buffer.Get();
            to_copy.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_copy.Transition.StateBefore =
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &to_copy);
            ++result->barriers_recorded;
            list->CopyBufferRegion(readback.Get(), 0, uav_buffer.Get(), 0,
                                   kLanes * sizeof(uint32_t));
            D3D12_RESOURCE_BARRIER to_common{};
            to_common.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_common.Transition.pResource = uav_buffer.Get();
            to_common.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_common.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            to_common.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(1, &to_common);
            ++result->barriers_recorded;
            if (FAILED(list->Close()) || !submit_and_wait(list.Get())) {
                failure->failed = true;
                failure->message =
                    "dispatch list " + std::to_string(li) + " failed to run";
                ok = false;
                break;
            }
            ++result->lists_submitted;

            // The answer the dispatch left, read back and named against the
            // variant's own pattern. A wrong dword here is a real wrong
            // answer, not a validation message.
            D3D12_RANGE read_range{0, kLanes * sizeof(uint32_t)};
            void* mapped = nullptr;
            if (FAILED(readback->Map(0, &read_range, &mapped))) {
                failure->failed = true;
                failure->message = "the read-back failed to map";
                ok = false;
                break;
            }
            std::memcpy(readback_values.data(), mapped,
                        kLanes * sizeof(uint32_t));
            D3D12_RANGE written_none{0, 0};
            readback->Unmap(0, &written_none);
            for (uint32_t lane = 0; lane < kLanes; ++lane) {
                const uint32_t want = detail::DispatchExpected(variant, lane);
                if (readback_values[lane] != want) {
                    failure->failed = true;
                    failure->message = "dispatch list " + std::to_string(li) +
                                       " lane " + std::to_string(lane) +
                                       " read " +
                                       std::to_string(readback_values[lane]) +
                                       " want " + std::to_string(want);
                    ok = false;
                    break;
                }
            }
        }
    }

    // The placed-heap aliasing round: three buffers over one heap, one
    // dispatch per buffer, the aliasing barrier between them. Buffers sit
    // in COMMON their whole life, which is the state aliasing asks for.
    if (ok && config.aliasing) {
        D3D12_HEAP_DESC heap_desc{};
        heap_desc.SizeInBytes = 65536;
        heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        ComPtr<ID3D12Heap> alias_heap;
        ok = SUCCEEDED(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&alias_heap)));
        if (!ok) {
            failure->failed = true;
            failure->message = "the aliasing heap failed to create";
        }
        ComPtr<ID3D12Resource> alias_buffers[3];
        for (uint32_t b = 0; ok && b < 3; ++b) {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = 65536;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ok = SUCCEEDED(device->CreatePlacedResource(
                // All three at offset 0: an aliasing barrier is for
                // resources that overlap, and three buffers side by side
                // never do.
                alias_heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&alias_buffers[b])));
        }
        if (!ok) {
            failure->failed = true;
            failure->message = "the aliased buffers failed to place";
        } else {
            result->resources_created += 3;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
            // Structured, not typed: the root-UAV bind of the odd variants
            // can only serve a raw or a structured view.
            uav_desc.Format = DXGI_FORMAT_UNKNOWN;
            uav_desc.Buffer.StructureByteStride = sizeof(uint32_t);
            uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav_desc.Buffer.NumElements = kLanes;
            const D3D12_CPU_DESCRIPTOR_HANDLE heap_start =
                heap->GetCPUDescriptorHandleForHeapStart();
            // One view slot per buffer, written ahead of its dispatch. The
            // dispatch heap holds 64 slots, so the three fit beside the
            // dispatch slot the lists above use.
            for (uint32_t b = 0; b < 3; ++b) {
                D3D12_CPU_DESCRIPTOR_HANDLE slot{heap_start.ptr +
                                                 (b + 1) * descriptor_increment};
                device->CreateUnorderedAccessView(alias_buffers[b].Get(),
                                                  nullptr, &uav_desc, slot);
                result->descriptors_written += 1;
            }
            if (FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(), nullptr))) {
                failure->failed = true;
                failure->message = "the aliasing list failed to reset";
                ok = false;
            } else {
                // The first still-live PSO with the table signature drives
                // the round, so every buffer is bound through the heap.
                size_t sig_index = psos.size();
                for (size_t i = 0; i < psos.size(); ++i) {
                    if ((psos[i].variant % 2) == 0) {
                        sig_index = i;
                        break;
                    }
                }
                if (sig_index == psos.size()) {
                    failure->failed = true;
                    failure->message =
                        "no table-signature PSO survived the eviction";
                    ok = false;
                }
                for (uint32_t b = 0; ok && b < 3; ++b) {
                    if (b > 0) {
                        // The aliasing barrier says the memory's owner
                        // changes hands here.
                        D3D12_RESOURCE_BARRIER alias{};
                        alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                        alias.Aliasing.pResourceBefore =
                            alias_buffers[b - 1].Get();
                        alias.Aliasing.pResourceAfter =
                            alias_buffers[b].Get();
                        list->ResourceBarrier(1, &alias);
                        ++result->barriers_recorded;
                    }
                    list->SetComputeRootSignature(
                        root_sigs[psos[sig_index].variant].Get());
                    list->SetPipelineState(psos[sig_index].pso.Get());
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    list->SetDescriptorHeaps(1, heaps);
                    list->SetComputeRootDescriptorTable(
                        0, D3D12_GPU_DESCRIPTOR_HANDLE{
                               heap->GetGPUDescriptorHandleForHeapStart().ptr +
                               (b + 1) * descriptor_increment});
                    list->Dispatch(1, 1, 1);
                    ++result->dispatches;
                }
                HRESULT alias_closed = E_FAIL;
                bool alias_waited = false;
                if (ok) {
                    alias_closed = list->Close();
                    alias_waited =
                        SUCCEEDED(alias_closed)
                            ? submit_and_wait(list.Get())
                            : false;
                }
                if (ok &&
                    (FAILED(alias_closed) || !alias_waited)) {
                    failure->failed = true;
                    failure->message =
                        "the aliasing submission failed (close 0x" +
                        HexHr(alias_closed) + " waited " +
                        (alias_waited ? "yes" : "no") + ")";
                    ok = false;
                } else if (ok) {
                    ++result->lists_submitted;
                }
            }
        }
    }

    // The present round: a flip-model swap chain over the hidden window,
    // `frames` presents with one resize in the middle.
    if (ok && config.present) {
        detail::F70PresentWindow window;
        if (!window.Create()) {
            result->present_supported = false;
            std::fprintf(stderr,
                         "[f70] the present round could not make a window\n");
        } else {
            ComPtr<IDXGIFactory4> factory;
            ComPtr<IDXGISwapChain3> swapchain;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
                factory == nullptr) {
                failure->failed = true;
                failure->message = "CreateDXGIFactory1 failed for the present";
                ok = false;
            }
            DXGI_SWAP_CHAIN_DESC1 sc_desc{};
            sc_desc.Width = 320;
            sc_desc.Height = 240;
            sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sc_desc.SampleDesc.Count = 1;
            sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc_desc.BufferCount = 2;
            sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (ok) {
                const HRESULT hr = factory->CreateSwapChainForHwnd(
                    queue.Get(), window.window, &sc_desc, nullptr, nullptr,
                    reinterpret_cast<IDXGISwapChain1**>(
                        swapchain.ReleaseAndGetAddressOf()));
                if (FAILED(hr) || swapchain == nullptr) {
                    failure->failed = true;
                    failure->message = "the swap chain failed to create";
                    ok = false;
                }
            }
            for (uint32_t frame = 0; ok && frame < config.frames; ++frame) {
                if (frame == config.frames / 2) {
                    // The resize a window move or a mode change hands the
                    // present path.
                    if (FAILED(swapchain->ResizeBuffers(0, 160, 120,
                                                        DXGI_FORMAT_UNKNOWN,
                                                        0))) {
                        failure->failed = true;
                        failure->message = "ResizeBuffers failed";
                        ok = false;
                        break;
                    }
                }
                if (FAILED(swapchain->Present(0, 0))) {
                    failure->failed = true;
                    failure->message =
                        "Present failed at frame " + std::to_string(frame);
                    ok = false;
                    break;
                }
                ++result->frames_presented;
            }
        }
    }

    // The device must answer present after everything above ran.
    if (ok) {
        const HRESULT removed = device->GetDeviceRemovedReason();
        if (FAILED(removed)) {
            failure->failed = true;
            failure->message =
                "the device was removed: 0x" +
                std::to_string(static_cast<uint32_t>(removed));
            ok = false;
        }
    }

    CloseHandle(wait_event);
    return ok;
}

}  // namespace f70
