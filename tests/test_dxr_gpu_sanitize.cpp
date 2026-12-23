// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage D4: the GPU sanitization of a geometry the CPU cannot read, and a live
// acceleration structure round trip over it.
//
// The test drives the code the shim runs (`src/shims/xbox_bvh_builder_gpu.h`)
// against a real device and checks, in this order:
//
//   1. the three programs are assembled as DXIL, judged by the system
//      dxil.dll offline - the runtime path no longer runs it by default (#356) -
//      and turned into pipeline states;
//   2. `clamp_ib` and `copy_vb` run as dispatches over a DEFAULT-heap geometry
//      (a heap the CPU cannot map), with the indices clamped and the positions
//      that are not finite scrubbed, read back and compared against the values
//      the passes are specified to produce;
//   3. the buffers those dispatches wrote are themselves unmappable, so the
//      pass provably worked on the GPU and not on a CPU copy;
//   4. where the device has DXR, a bottom-level structure is built from the
//      sanitized geometry, cloned, compacted, serialized, deserialized and used
//      by a top-level structure, with the postbuild sizes read back and the
//      device checked for removal after every step.
//
// Step 4 is skipped, not failed, on a device without DXR: the runner still has
// to say so honestly rather than pretend the round trip ran.

#include "sx_check.h"
#include "skip_report.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>

#include "xbox_bvh_builder_gpu.h"

namespace bvh_gpu = blackwall::bvh::gpu;

// The console builder's single-structure entry, the one a title calls. Its
// definition is in src/shims/xbox_bvh_builder_shim.cpp, which this test builds
// in so it can drive the same code the shipping shim runs.
extern "C" void BwXboxBvhBuildSingle(void* self, void* cmd_list, const void* desc,
                                     uint32_t num_postbuild, const void* postbuild);

// The batched build, the serialized round trip and the discard of a structure,
// all defined in the shim this test builds in.
extern "C" void BwXboxBvhBuildBatchedX(void* self, void* cmd_list, uint32_t num_descs,
                                      const void* descs);
extern "C" int32_t BwXboxBvhSerializeX(void* self, uint64_t structure_va, void* blob,
                                       uint64_t blob_size, uint64_t* out_size);
extern "C" int32_t BwXboxBvhRehydrateFromBlobX(void* self, uint64_t dest_va, const void* blob,
                                               uint64_t blob_size, uint64_t result_bytes);
extern "C" int32_t BwXboxBvhDiscardX(void* self, uint64_t structure_va);

namespace {

// The command recording the whole test shares: one queue, one allocator and
// one list, submitted and waited on once per step.
struct Gpu {
    ID3D12Device5* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList4* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    uint64_t fence_value = 0;

    ~Gpu() {
        if (event) CloseHandle(event);
        if (fence) fence->Release();
        if (list) list->Release();
        if (allocator) allocator->Release();
        if (queue) queue->Release();
        if (device) device->Release();
    }

    // A hardware device, and WARP when `warp` is set or there is no hardware
    // one. The sanitization is a compute dispatch and runs on either.
    bool Create(bool warp) {
        EnableDebugLayer();
        IUnknown* adapter = nullptr;
        IDXGIFactory4* factory = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory != nullptr) {
            IDXGIAdapter1* found = nullptr;
            if (warp) {
                factory->EnumWarpAdapter(IID_PPV_ARGS(&found));
            } else if (FAILED(factory->EnumAdapters1(0, &found))) {
                found = nullptr;
            }
            adapter = found;
        }
        HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0,
                                       __uuidof(ID3D12Device5),
                                       reinterpret_cast<void**>(&device));
        if (adapter != nullptr) {
            adapter->Release();
        }
        if (factory != nullptr) {
            factory->Release();
        }
        if (FAILED(hr) || device == nullptr) {
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
                                             nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        return event != nullptr;
    }

    // Runs the recorded list and waits for it, the way a title's frame does.
    bool Submit() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t value = ++fence_value;
        if (FAILED(queue->Signal(fence, value))) return false;
        if (fence->GetCompletedValue() < value) {
            if (FAILED(fence->SetEventOnCompletion(value, event))) return false;
            if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) return false;
        }
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator, nullptr))) return false;
        return true;
    }

    bool removed() const { return device->GetDeviceRemovedReason() != S_OK; }

    // The debug layer's stored messages, counted so a barrier or a resource
    // state the run got wrong is reported instead of scrolled past. The debug
    // layer is optional: an image without the Graphics Tools feature cannot
    // enable it, and the test says so rather than failing.
    bool debug_layer = false;
    uint32_t debug_errors = 0;
    uint32_t debug_corruptions = 0;

    // Turns the debug layer on when the host has one. Called before the device
    // is created, which is the only time the layer may be enabled.
    void EnableDebugLayer() {
        ID3D12Debug* debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug != nullptr) {
            debug->EnableDebugLayer();
            debug->Release();
            debug_layer = true;
        }
    }

    // Counts what the debug layer stored: corruption is the severity that means
    // the run could not be trusted, an error is a violation worth printing. The
    // errors this test raises on purpose are the `Map` calls it makes on
    // DEFAULT-heap buffers to prove the CPU cannot touch them, which the debug
    // layer reports as an illegal Map.
    void CountDebugMessages() {
        if (!debug_layer) return;
        ID3D12InfoQueue* info_queue = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&info_queue))) || info_queue == nullptr) return;
        const UINT64 count = info_queue->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T length = 0;
            if (FAILED(info_queue->GetMessage(i, nullptr, &length)) || length == 0) continue;
            std::vector<char> bytes(length);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(info_queue->GetMessage(i, message, &length))) continue;
            if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                ++debug_corruptions;
                std::printf("[test_dxr_gpu_sanitize] debug: %s\n", message->pDescription);
            } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++debug_errors;
            }
        }
        info_queue->Release();
    }
};

// A committed buffer on the heap the caller names.
ID3D12Resource* MakeBuffer(ID3D12Device5* device, uint64_t bytes, D3D12_HEAP_TYPE heap,
                           D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = heap;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* out = nullptr;
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                               IID_PPV_ARGS(&out)))) {
        return nullptr;
    }
    return out;
}

void Transition(ID3D12GraphicsCommandList4* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

// Fills a DEFAULT-heap buffer from the CPU. The copy is a GPU one: the bytes
// go into an upload heap, which is mappable, and the DEFAULT heap itself is
// never mapped, which is the whole point of the pass under test.
bool UploadToDefault(Gpu& gpu, ID3D12Resource* destination, const void* bytes, uint64_t length,
                     D3D12_RESOURCE_STATES final_state) {
    ID3D12Resource* staging = MakeBuffer(gpu.device, length, D3D12_HEAP_TYPE_UPLOAD,
                                         D3D12_RESOURCE_STATE_GENERIC_READ,
                                         D3D12_RESOURCE_FLAG_NONE);
    if (staging == nullptr) return false;
    void* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, &mapped)) || mapped == nullptr) {
        staging->Release();
        return false;
    }
    std::memcpy(mapped, bytes, static_cast<size_t>(length));
    staging->Unmap(0, nullptr);

    Transition(gpu.list, destination, D3D12_RESOURCE_STATE_COMMON,
               D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.list->CopyBufferRegion(destination, 0, staging, 0, length);
    if (final_state != D3D12_RESOURCE_STATE_COPY_DEST) {
        Transition(gpu.list, destination, D3D12_RESOURCE_STATE_COPY_DEST, final_state);
    }
    const bool ok = gpu.Submit();
    staging->Release();
    return ok;
}

// Copies `length` bytes of `source`, starting at `offset`, into a readback heap
// and hands them back.
std::vector<uint8_t> DownloadRange(Gpu& gpu, ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                                   uint64_t offset, uint64_t length) {
    std::vector<uint8_t> out;
    ID3D12Resource* readback = MakeBuffer(gpu.device, length, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_FLAG_NONE);
    if (readback == nullptr) return out;
    Transition(gpu.list, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.list->CopyBufferRegion(readback, 0, source, offset, length);
    if (!gpu.Submit()) {
        readback->Release();
        return out;
    }
    void* mapped = nullptr;
    if (SUCCEEDED(readback->Map(0, nullptr, &mapped)) && mapped != nullptr) {
        out.assign(static_cast<const uint8_t*>(mapped),
                   static_cast<const uint8_t*>(mapped) + static_cast<size_t>(length));
        readback->Unmap(0, nullptr);
    }
    readback->Release();
    // The caller's resource goes back to where it was, so the next step can
    // transition it from the state it recorded.
    Transition(gpu.list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    gpu.Submit();
    return out;
}

// The whole of `source`, when the caller wants all of it.
std::vector<uint8_t> Download(Gpu& gpu, ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                              uint64_t length) {
    return DownloadRange(gpu, source, state, 0u, length);
}

float FloatFromBits(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t BitsFromFloat(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// #356: the three sanitize programs' DXIL verdict, judged the one way the batch
// judges it.  The runtime path no longer loads dxil.dll by default, so the
// test builds the very containers the sanitizer builds - the same
// `detail::BuildProgramDxbc` the sanitizer itself calls - and hands them to the
// validator directly.  This is the offline half of the claim; the pipeline
// states below are the live half.
enum class ContainerVerdict { kValidated, kNotInstalled, kRefused };

const char* ProgramName(uint32_t index) {
    return index == 0u ? "clamp_ib (u16)" : index == 1u ? "clamp_ib (u32)" : "copy_vb";
}

ContainerVerdict JudgeSanitizeContainers(std::string* error) {
    for (uint32_t k = 0; k < 3u; ++k) {
        const bvh_gpu::Program program = static_cast<bvh_gpu::Program>(k);
        std::vector<uint8_t> dxbc;
        std::string build_error;
        if (!bvh_gpu::detail::BuildProgramDxbc(program, &dxbc, &build_error)) {
            *error = std::string(ProgramName(k)) + " did not build: " + build_error;
            return ContainerVerdict::kRefused;
        }
        const blackwall::dxil::DxilValidationResult verdict =
            blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (!verdict.available) {
            *error = verdict.error;
            return ContainerVerdict::kNotInstalled;
        }
        if (!verdict.passed) {
            *error = std::string(ProgramName(k)) + ": " + verdict.error;
            return ContainerVerdict::kRefused;
        }
    }
    return ContainerVerdict::kValidated;
}

// The geometry the test sanitizes. The indices name vertices that are not
// there, and two positions are not finite, so both passes have work to do.
constexpr uint32_t kIndexCount = 12;
constexpr uint32_t kVertexCount = 4;
constexpr uint32_t kVertexStride = 16;  // position (three floats) and a colour word

struct Geometry {
    std::vector<uint16_t> indices16;
    std::vector<uint32_t> indices32;
    std::vector<float> vertices;

    void Build() {
        indices16 = {0, 1, 3, 9, 200, 2, 0, 3, 5, 65535, 1, 2};
        indices32 = {0, 1, 3, 9, 200, 2, 0, 3, 5, 70000, 1, 2};
        vertices.assign(static_cast<size_t>(kVertexCount) * (kVertexStride / 4u), 1.0f);
        for (uint32_t v = 0; v < kVertexCount; ++v) {
            float* position = vertices.data() + static_cast<size_t>(v) * (kVertexStride / 4u);
            position[0] = static_cast<float>(v);
            position[1] = static_cast<float>(v) + 0.5f;
            position[2] = static_cast<float>(v) + 0.25f;
            // The last dword of the vertex is not a position and must survive.
            position[3] = static_cast<float>(100u + v);
        }
        // Vertex 1's height is an infinity, vertex 3's depth a NaN: neither is
        // a position, and both are what `copy_vb` exists to scrub.
        vertices[static_cast<size_t>(1) * 4u + 1u] = FloatFromBits(0x7F800000u);
        vertices[static_cast<size_t>(3) * 4u + 2u] = FloatFromBits(0x7FC00001u);
        // Vertex 2's x is finite but past the largest position either sanitizer
        // keeps, so both must zero it: this is the threshold the CPU pass and
        // the GPU program share.
        vertices[static_cast<size_t>(2) * 4u + 0u] = 3.3e38f;
    }
};

// What `clamp_ib` is specified to produce: every index inside the vertex
// buffer, and nothing else changed.
template <typename T>
std::vector<uint32_t> ExpectedClampedIndices(const std::vector<T>& indices, uint32_t vertex_count) {
    std::vector<uint32_t> out;
    out.reserve(indices.size());
    const T limit = static_cast<T>(vertex_count ? vertex_count - 1u : 0u);
    for (T index : indices) {
        out.push_back(index > limit ? static_cast<uint32_t>(limit) : static_cast<uint32_t>(index));
    }
    return out;
}

// What `copy_vb` is specified to produce: the vertex moved as it is, except
// that a position component whose magnitude is past the largest position either
// sanitizer keeps reads as zero. `kLargestPositionBits` is the one threshold the
// CPU pass and the GPU program share, so a NaN, an infinity and a finite
// magnitude past `3.0e38f` all go to zero and nothing else does.
std::vector<float> ExpectedScrubbedVertices(const std::vector<float>& vertices,
                                            uint32_t position_words = 3u) {
    std::vector<float> out = vertices;
    for (size_t v = 0; v + 3u < out.size(); v += 4u) {
        for (size_t c = 0; c < position_words; ++c) {
            const uint32_t magnitude = BitsFromFloat(out[v + c]) & 0x7FFFFFFFu;
            if (magnitude > bvh_gpu::kLargestPositionBits) {
                out[v + c] = 0.0f;
            }
        }
    }
    return out;
}

// The sanitization step: both passes over the DEFAULT-heap geometry, with the
// results read back and checked against the specified behaviour.
struct Sanitized {
    ID3D12Resource* indices16 = nullptr;
    ID3D12Resource* indices32 = nullptr;
    ID3D12Resource* vertices = nullptr;
};

Sanitized RunSanitization(Gpu& gpu, bvh_gpu::Sanitizer& sanitizer,
                          const bvh_gpu::BufferView& index16_source,
                          const bvh_gpu::BufferView& index32_source,
                          const bvh_gpu::BufferView& vertex_source, const Geometry& geometry) {
    Sanitized out;
    std::string error;

    // The sources are in COMMON, which is the state the sanitizer expects a
    // source in and the state it leaves it in.
    bvh_gpu::PassStats stats16{};
    const bvh_gpu::BufferView idx16 =
        sanitizer.ClampIndices(gpu.list, index16_source, bvh_gpu::IndexWidth::kU16, kIndexCount,
                               kVertexCount, &stats16, &error);
    SX_REQUIRE(idx16.valid());
    SX_REQUIRE(stats16.executed);
    SX_REQUIRE(stats16.dispatches == 1u);
    SX_REQUIRE(stats16.elements == kIndexCount);

    bvh_gpu::PassStats stats32{};
    const bvh_gpu::BufferView idx32 =
        sanitizer.ClampIndices(gpu.list, index32_source, bvh_gpu::IndexWidth::kU32, kIndexCount,
                               kVertexCount, &stats32, &error);
    SX_REQUIRE(idx32.valid());
    SX_REQUIRE(stats32.executed);
    SX_REQUIRE(stats32.dispatches == 1u);

    bvh_gpu::PassStats vertex_stats{};
    const bvh_gpu::BufferView vertices = sanitizer.CopyVertices(
        gpu.list, vertex_source, kVertexStride, kVertexCount, 3u, &vertex_stats, &error);
    SX_REQUIRE(vertices.valid());
    SX_REQUIRE(vertex_stats.executed);
    SX_REQUIRE(vertex_stats.dispatches == 1u);
    SX_REQUIRE(vertex_stats.elements == kVertexCount * (kVertexStride / 4u));
    SX_REQUIRE(gpu.Submit());
    SX_REQUIRE(!gpu.removed());

    // A vertex format whose position is two floats says so, and the pass then
    // moves the third dword as it is.
    bvh_gpu::PassStats short_stats{};
    const bvh_gpu::BufferView short_copy = sanitizer.CopyVertices(
        gpu.list, vertex_source, kVertexStride, kVertexCount, 2u, &short_stats, &error);
    SX_REQUIRE(short_copy.valid());
    SX_REQUIRE(short_stats.executed);
    SX_REQUIRE(gpu.Submit());

    // The buffers the dispatches wrote are DEFAULT heap: the CPU cannot map
    // them, which is what makes the passes GPU work rather than a CPU copy.
    void* mapped = nullptr;
    SX_REQUIRE(FAILED(idx16.resource->Map(0, nullptr, &mapped)));
    SX_REQUIRE(FAILED(idx32.resource->Map(0, nullptr, &mapped)));
    SX_REQUIRE(FAILED(vertices.resource->Map(0, nullptr, &mapped)));

    // The clamped indices are the ones the pass is specified to produce, and
    // the source index buffers were not modified by it.
    const std::vector<uint8_t> read16 =
        Download(gpu, idx16.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 static_cast<uint64_t>(kIndexCount) * 4u);
    SX_REQUIRE(read16.size() == static_cast<size_t>(kIndexCount) * 4u);
    const auto expected16 = ExpectedClampedIndices(geometry.indices16, kVertexCount);
    for (uint32_t i = 0; i < kIndexCount; ++i) {
        uint32_t value = 0;
        std::memcpy(&value, read16.data() + static_cast<size_t>(i) * 4u, 4u);
        SX_REQUIRE(value == expected16[i]);
    }
    const std::vector<uint8_t> read32 =
        Download(gpu, idx32.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 static_cast<uint64_t>(kIndexCount) * 4u);
    SX_REQUIRE(read32.size() == static_cast<size_t>(kIndexCount) * 4u);
    const auto expected32 = ExpectedClampedIndices(geometry.indices32, kVertexCount);
    for (uint32_t i = 0; i < kIndexCount; ++i) {
        uint32_t value = 0;
        std::memcpy(&value, read32.data() + static_cast<size_t>(i) * 4u, 4u);
        SX_REQUIRE(value == expected32[i]);
    }

    const std::vector<uint8_t> source_indices =
        Download(gpu, index16_source.resource, D3D12_RESOURCE_STATE_COMMON,
                 static_cast<uint64_t>(kIndexCount) * 2u);
    SX_REQUIRE(source_indices.size() == static_cast<size_t>(kIndexCount) * 2u);
    SX_REQUIRE(std::memcmp(source_indices.data(), geometry.indices16.data(),
                           static_cast<size_t>(kIndexCount) * 2u) == 0);

    // The vertices were moved as they are, apart from the positions that are
    // not finite.
    const uint64_t vertex_bytes = static_cast<uint64_t>(kVertexCount) * kVertexStride;
    const std::vector<uint8_t> read_vertices =
        Download(gpu, vertices.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 vertex_bytes);
    SX_REQUIRE(read_vertices.size() == static_cast<size_t>(vertex_bytes));
    const auto expected_vertices = ExpectedScrubbedVertices(geometry.vertices);
    for (size_t i = 0; i < expected_vertices.size(); ++i) {
        SX_REQUIRE(std::memcmp(read_vertices.data() + i * 4u, &expected_vertices[i], 4u) == 0);
    }
    // The scrub is real: the source carried an infinity, a NaN and a finite
    // magnitude past the largest position, and the copy carries none of them.
    SX_REQUIRE(BitsFromFloat(expected_vertices[1u * 4u + 1u]) == 0u);
    SX_REQUIRE(BitsFromFloat(expected_vertices[3u * 4u + 2u]) == 0u);
    SX_REQUIRE(BitsFromFloat(geometry.vertices[1u * 4u + 1u]) == 0x7F800000u);
    SX_REQUIRE(BitsFromFloat(geometry.vertices[3u * 4u + 2u]) == 0x7FC00001u);
    // 3.3e38 is finite and past the threshold both sanitizers use, so the GPU
    // zeroes it exactly as the CPU pass in the shim does.
    const uint32_t huge_bits = BitsFromFloat(geometry.vertices[2u * 4u + 0u]);
    SX_REQUIRE(huge_bits < 0x7F800000u);
    SX_REQUIRE(huge_bits > bvh_gpu::kLargestPositionBits);
    SX_REQUIRE(BitsFromFloat(expected_vertices[2u * 4u + 0u]) == 0u);
    // The colour dword of the scrubbed vertices came through untouched.
    for (uint32_t v = 0; v < kVertexCount; ++v) {
        uint32_t colour = 0;
        std::memcpy(&colour, read_vertices.data() + static_cast<size_t>(v) * kVertexStride + 12u,
                    4u);
        SX_REQUIRE(colour == BitsFromFloat(geometry.vertices[static_cast<size_t>(v) * 4u + 3u]));
    }

    // The two-component copy: only the first two dwords of a vertex are its
    // position, so the third is moved as it is even where it is not finite, and
    // the first two are scrubbed exactly as the three-component copy scrubs
    // them.
    const std::vector<uint8_t> read_short =
        Download(gpu, short_copy.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 vertex_bytes);
    SX_REQUIRE(read_short.size() == static_cast<size_t>(vertex_bytes));
    const auto expected_short = ExpectedScrubbedVertices(geometry.vertices, 2u);
    for (size_t i = 0; i < expected_short.size(); ++i) {
        SX_REQUIRE(std::memcmp(read_short.data() + i * 4u, &expected_short[i], 4u) == 0);
    }
    uint32_t short_third = 0;
    std::memcpy(&short_third, read_short.data() + 3u * kVertexStride + 8u, 4u);
    SX_REQUIRE(short_third == 0x7FC00001u);
    uint32_t long_third = 0;
    std::memcpy(&long_third, read_vertices.data() + 3u * kVertexStride + 8u, 4u);
    SX_REQUIRE(long_third == 0u);
    short_copy.resource->Release();

    out.indices16 = idx16.resource;
    out.indices32 = idx32.resource;
    out.vertices = vertices.resource;
    return out;
}

// The live structure round trip: build, clone, compact, serialize,
// deserialize, and a top-level structure over the result.
void RunStructureRoundTrip(Gpu& gpu, ID3D12Resource* vertex_buffer,
                           ID3D12Resource* index_buffer) {
    D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
    geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geometry.Triangles.IndexCount = kIndexCount;
    geometry.Triangles.VertexCount = 0;  // indexed: the count comes from the indices
    geometry.Triangles.IndexBuffer = index_buffer->GetGPUVirtualAddress();
    geometry.Triangles.VertexBuffer.StartAddress = vertex_buffer->GetGPUVirtualAddress();
    geometry.Triangles.VertexBuffer.StrideInBytes = kVertexStride;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
                   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
                   D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.NumDescs = 1;
    inputs.pGeometryDescs = &geometry;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
    SX_REQUIRE(prebuild.ResultDataMaxSizeInBytes > 0);
    SX_REQUIRE(prebuild.ScratchDataSizeInBytes > 0);

    const uint64_t result_bytes = (prebuild.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
    const uint64_t scratch_bytes = (prebuild.ScratchDataSizeInBytes + 255ull) & ~255ull;
    ID3D12Resource* blas = MakeBuffer(
        gpu.device, result_bytes, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* clone = MakeBuffer(
        gpu.device, result_bytes, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* scratch = MakeBuffer(gpu.device, scratch_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    SX_REQUIRE(blas != nullptr);
    SX_REQUIRE(clone != nullptr);
    SX_REQUIRE(scratch != nullptr);

    // 1. The build and the clone, in one list, with the compacted size asked
    //    for right behind the build.
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
    build.Inputs = inputs;
    build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
    build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    gpu.list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    D3D12_RESOURCE_BARRIER uav{};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav.UAV.pResource = blas;
    gpu.list->ResourceBarrier(1, &uav);

    ID3D12Resource* compacted_size_buffer =
        MakeBuffer(gpu.device, 8u, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* current_size_buffer =
        MakeBuffer(gpu.device, 8u, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_FLAG_NONE);
    SX_REQUIRE(compacted_size_buffer != nullptr);
    SX_REQUIRE(current_size_buffer != nullptr);
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC compacted_info{};
    compacted_info.InfoType =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
    compacted_info.DestBuffer = compacted_size_buffer->GetGPUVirtualAddress();
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC infos[] = {compacted_info};
    gpu.list->EmitRaytracingAccelerationStructurePostbuildInfo(&infos[0], 1,
                                                              &build.DestAccelerationStructureData);

    gpu.list->CopyRaytracingAccelerationStructure(
        clone->GetGPUVirtualAddress(), blas->GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    SX_REQUIRE(gpu.Submit());
    SX_REQUIRE(!gpu.removed());

    const std::vector<uint8_t> size_bytes =
        Download(gpu, compacted_size_buffer, D3D12_RESOURCE_STATE_COPY_DEST, 8u);
    SX_REQUIRE(size_bytes.size() == 8u);
    uint64_t compacted_bytes = 0;
    std::memcpy(&compacted_bytes, size_bytes.data(), 8u);
    SX_REQUIRE(compacted_bytes > 0);
    SX_REQUIRE(compacted_bytes <= prebuild.ResultDataMaxSizeInBytes);

    // 2. The compacted copy of the clone.
    const uint64_t compacted_allocation = (compacted_bytes + 255ull) & ~255ull;
    ID3D12Resource* compact = MakeBuffer(
        gpu.device, compacted_allocation, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    SX_REQUIRE(compact != nullptr);
    gpu.list->CopyRaytracingAccelerationStructure(
        compact->GetGPUVirtualAddress(), clone->GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
    SX_REQUIRE(gpu.Submit());
    SX_REQUIRE(!gpu.removed());

    // 3. Serialize the compacted structure, then deserialize it into a fresh
    //    one, which is the round trip a rehydration takes. Serialization
    //    writes the destination as a UAV and deserialization reads it as a
    //    shader resource, so the buffer is transitioned between the two.
    ID3D12Resource* serialized = MakeBuffer(
        gpu.device, compacted_allocation, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* rehydrated = MakeBuffer(
        gpu.device, result_bytes, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    SX_REQUIRE(serialized != nullptr);
    SX_REQUIRE(rehydrated != nullptr);
    gpu.list->CopyRaytracingAccelerationStructure(
        serialized->GetGPUVirtualAddress(), compact->GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE);
    D3D12_RESOURCE_BARRIER serialized_uav{};
    serialized_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    serialized_uav.UAV.pResource = serialized;
    gpu.list->ResourceBarrier(1, &serialized_uav);
    Transition(gpu.list, serialized, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    gpu.list->CopyRaytracingAccelerationStructure(
        rehydrated->GetGPUVirtualAddress(), serialized->GetGPUVirtualAddress(),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE);
    SX_REQUIRE(gpu.Submit());
    SX_REQUIRE(!gpu.removed());

    // The rehydrated structure answers the same postbuild sizes as the one it
    // came from, so it is a structure and not a copy of the bytes it was not
    // built from.
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC rehydrated_info{};
    rehydrated_info.InfoType =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
    rehydrated_info.DestBuffer = current_size_buffer->GetGPUVirtualAddress();
    const UINT64 rehydrated_va = rehydrated->GetGPUVirtualAddress();
    gpu.list->EmitRaytracingAccelerationStructurePostbuildInfo(&rehydrated_info, 1,
                                                              &rehydrated_va);
    SX_REQUIRE(gpu.Submit());
    const std::vector<uint8_t> rehydrated_size =
        Download(gpu, current_size_buffer, D3D12_RESOURCE_STATE_COPY_DEST, 8u);
    SX_REQUIRE(rehydrated_size.size() == 8u);
    uint64_t rehydrated_bytes = 0;
    std::memcpy(&rehydrated_bytes, rehydrated_size.data(), 8u);
    SX_REQUIRE(rehydrated_bytes == compacted_bytes);

    // 4. An instance of the rehydrated structure, in a top-level build.
    ID3D12Resource* instance_buffer = MakeBuffer(
        gpu.device, sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    SX_REQUIRE(instance_buffer != nullptr);
    D3D12_RAYTRACING_INSTANCE_DESC instance{};
    instance.InstanceID = 1u;
    instance.InstanceMask = 0xFFu;
    instance.InstanceContributionToHitGroupIndex = 0u;
    instance.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
    instance.AccelerationStructure = rehydrated->GetGPUVirtualAddress();
    instance.Transform[0][0] = 1.0f;
    instance.Transform[1][1] = 1.0f;
    instance.Transform[2][2] = 1.0f;
    SX_REQUIRE(UploadToDefault(gpu, instance_buffer, &instance, sizeof(instance),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas_inputs{};
    tlas_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlas_inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
                        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    tlas_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    tlas_inputs.NumDescs = 1;
    tlas_inputs.InstanceDescs = instance_buffer->GetGPUVirtualAddress();
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlas_prebuild{};
    gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&tlas_inputs, &tlas_prebuild);
    SX_REQUIRE(tlas_prebuild.ResultDataMaxSizeInBytes > 0);
    const uint64_t tlas_bytes = (tlas_prebuild.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
    const uint64_t tlas_scratch_bytes = (tlas_prebuild.ScratchDataSizeInBytes + 255ull) & ~255ull;
    ID3D12Resource* tlas = MakeBuffer(
        gpu.device, tlas_bytes, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* tlas_scratch = MakeBuffer(gpu.device, tlas_scratch_bytes,
                                              D3D12_HEAP_TYPE_DEFAULT,
                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    SX_REQUIRE(tlas != nullptr);
    SX_REQUIRE(tlas_scratch != nullptr);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlas_build{};
    tlas_build.Inputs = tlas_inputs;
    tlas_build.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
    tlas_build.ScratchAccelerationStructureData = tlas_scratch->GetGPUVirtualAddress();
    gpu.list->BuildRaytracingAccelerationStructure(&tlas_build, 0, nullptr);
    D3D12_RESOURCE_BARRIER tlas_uav{};
    tlas_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    tlas_uav.UAV.pResource = tlas;
    gpu.list->ResourceBarrier(1, &tlas_uav);
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC current_info{};
    current_info.InfoType =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE;
    current_info.DestBuffer = compacted_size_buffer->GetGPUVirtualAddress();
    gpu.list->EmitRaytracingAccelerationStructurePostbuildInfo(
        &current_info, 1, &tlas_build.DestAccelerationStructureData);
    SX_REQUIRE(gpu.Submit());
    SX_REQUIRE(!gpu.removed());

    const std::vector<uint8_t> tlas_size =
        Download(gpu, compacted_size_buffer, D3D12_RESOURCE_STATE_COPY_DEST, 8u);
    SX_REQUIRE(tlas_size.size() == 8u);
    uint64_t tlas_current = 0;
    std::memcpy(&tlas_current, tlas_size.data(), 8u);
    SX_REQUIRE(tlas_current > 0);
    SX_REQUIRE(tlas_current <= tlas_prebuild.ResultDataMaxSizeInBytes);

    std::printf(
        "[test_dxr_gpu_sanitize] round trip: blas max=%llu compacted=%llu tlas current=%llu\n",
        static_cast<unsigned long long>(prebuild.ResultDataMaxSizeInBytes),
        static_cast<unsigned long long>(compacted_bytes),
        static_cast<unsigned long long>(tlas_current));

    serialized->Release();
    rehydrated->Release();
    compact->Release();
    instance_buffer->Release();
    tlas->Release();
    tlas_scratch->Release();
    compacted_size_buffer->Release();
    current_size_buffer->Release();
    blas->Release();
    clone->Release();
    scratch->Release();
}

// The dispatch plan, which is what keeps a geometry larger than one dispatch
// may cover from being recorded as a dispatch D3D12 rejects (65535 thread
// groups per dimension) or from silently covering only its first part.
void RunDispatchPlanChecks() {
    constexpr uint32_t kGroups = bvh_gpu::detail::kMaxThreadGroupsPerDispatch;
    constexpr uint32_t kThreads = bvh_gpu::detail::kThreadsPerGroup;
    SX_REQUIRE(kGroups == 65535u);
    SX_REQUIRE(kThreads == 64u);

    // The geometry the rest of the test uses fits in one dispatch. (`small` is
    // `#define small char` in rpcndr.h, so the plan is not named that.)
    const bvh_gpu::detail::DispatchPlan tiny = bvh_gpu::detail::PlanDispatches(kIndexCount);
    SX_REQUIRE(tiny.dispatches == 1u);
    SX_REQUIRE(tiny.thread_groups == 1u);
    SX_REQUIRE(tiny.threads_per_dispatch == kThreads);

    // Exactly one dispatch's worth of elements is still one dispatch, and it
    // asks for exactly the groups the limit allows.
    const uint32_t one_dispatch = kGroups * kThreads;
    const bvh_gpu::detail::DispatchPlan at_limit = bvh_gpu::detail::PlanDispatches(one_dispatch);
    SX_REQUIRE(at_limit.dispatches == 1u);
    SX_REQUIRE(at_limit.thread_groups == kGroups);

    // One element past it needs two dispatches, and neither asks for more
    // groups than the limit.
    const bvh_gpu::detail::DispatchPlan past_limit =
        bvh_gpu::detail::PlanDispatches(one_dispatch + 1u);
    SX_REQUIRE(past_limit.dispatches == 2u);
    SX_REQUIRE(past_limit.thread_groups == kGroups);
    SX_REQUIRE(static_cast<uint64_t>(past_limit.dispatches) * past_limit.threads_per_dispatch >=
               static_cast<uint64_t>(one_dispatch) + 1u);

    // Six million indices, which is two million triangles and a size a console
    // index buffer reaches, covers every element across its dispatches.
    const uint32_t six_million = 6000000u;
    const bvh_gpu::detail::DispatchPlan big = bvh_gpu::detail::PlanDispatches(six_million);
    SX_REQUIRE(big.dispatches > 1u);
    SX_REQUIRE(big.thread_groups <= kGroups);
    SX_REQUIRE(static_cast<uint64_t>(big.dispatches) * big.threads_per_dispatch >= six_million);

    // The top of the element range neither wraps the group count nor leaves
    // elements uncovered.
    const bvh_gpu::detail::DispatchPlan top = bvh_gpu::detail::PlanDispatches(0xFFFFFFFFu);
    SX_REQUIRE(top.dispatches > 1u);
    SX_REQUIRE(top.thread_groups <= kGroups);
    SX_REQUIRE(static_cast<uint64_t>(top.dispatches) * top.threads_per_dispatch >= 0xFFFFFFFFull);
}

// ---------------------------------------------------------------------------
// The end-to-end case: the shim's own single-structure entry, driven with the
// geometry both review blockers were about - a two-byte index buffer in a heap
// the CPU cannot read, recorded with its vertex count.
//
// The builder must clamp the indices by dispatch into a four-byte buffer and
// hand the structure build that width. The console's descriptor says two-byte
// indices, so a build that kept the descriptor's width would read every index as
// a pair (index, 0) and corrupt the structure silently. The second half of the
// case drives the same entry with a geometry recorded without a vertex count,
// which must be refused rather than clamped to nothing.
// ---------------------------------------------------------------------------

// The console's build descriptor and builder object: the layouts the shim
// declares (0x30 and 0x18 bytes).
struct ShimBuildInputs {
    uint32_t kind;  // 0 = TOP_LEVEL, 1 = BOTTOM_LEVEL
    uint32_t flags;
    uint32_t num_descs;
    uint32_t descs_layout;
    uint64_t descs;
};
struct ShimBuildDesc {
    uint64_t dest_va;
    ShimBuildInputs inputs;
    uint64_t source_va;
    uint64_t scratch_va;
};
struct ShimObject {
    void* device;
    uint64_t flags;
    uint64_t reserved;
};
static_assert(sizeof(ShimBuildInputs) == 0x18, "the console's build inputs");
static_assert(sizeof(ShimBuildDesc) == 0x30, "the console's build descriptor");
static_assert(sizeof(ShimObject) == 0x18, "the console's builder object");

// The console's format codes the shim translates from.
constexpr uint32_t kConsoleFormatR32G32B32Float = 1u;
constexpr uint32_t kConsoleFormatR16Uint = 57u;

void RunShimBuild(Gpu& gpu, const Geometry& geometry) {
    // The builder's GPU side runs on the device this test created, so the
    // DEFAULT-heap resources it made are the ones the dispatches read.
    bvh_gpu::HostDeviceOverride() = gpu.device;

    const uint64_t index_bytes = static_cast<uint64_t>(kIndexCount) * 2u;
    const uint64_t vertex_bytes = static_cast<uint64_t>(kVertexCount) * kVertexStride;
    ID3D12Resource* index_buffer =
        MakeBuffer(gpu.device, index_bytes, D3D12_HEAP_TYPE_DEFAULT,
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* vertex_buffer =
        MakeBuffer(gpu.device, vertex_bytes, D3D12_HEAP_TYPE_DEFAULT,
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    SX_REQUIRE(index_buffer != nullptr);
    SX_REQUIRE(vertex_buffer != nullptr);
    SX_REQUIRE(UploadToDefault(gpu, index_buffer, geometry.indices16.data(), index_bytes,
                               D3D12_RESOURCE_STATE_COMMON));
    SX_REQUIRE(UploadToDefault(gpu, vertex_buffer, geometry.vertices.data(), vertex_bytes,
                               D3D12_RESOURCE_STATE_COMMON));
    // The buffers are DEFAULT heap: the CPU cannot map them, which is what makes
    // this the geometry the GPU form exists for.
    void* mapped = nullptr;
    SX_REQUIRE(FAILED(index_buffer->Map(0, nullptr, &mapped)));

    bvh_gpu::Geometry().Add(index_buffer->GetGPUVirtualAddress(), index_buffer, index_bytes,
                            kVertexCount);
    bvh_gpu::Geometry().Add(vertex_buffer->GetGPUVirtualAddress(), vertex_buffer, vertex_bytes,
                            kVertexCount);

    D3D12_RAYTRACING_GEOMETRY_DESC geometry_desc{};
    geometry_desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geometry_desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry_desc.Triangles.IndexFormat = static_cast<DXGI_FORMAT>(kConsoleFormatR16Uint);
    geometry_desc.Triangles.VertexFormat = static_cast<DXGI_FORMAT>(kConsoleFormatR32G32B32Float);
    geometry_desc.Triangles.IndexCount = kIndexCount;
    geometry_desc.Triangles.VertexCount = 0u;  // indexed: the count comes from the record
    geometry_desc.Triangles.IndexBuffer = index_buffer->GetGPUVirtualAddress();
    geometry_desc.Triangles.VertexBuffer.StartAddress = vertex_buffer->GetGPUVirtualAddress();
    geometry_desc.Triangles.VertexBuffer.StrideInBytes = kVertexStride;

    ShimBuildDesc build{};
    build.dest_va = 0x2A0000000ull;
    build.inputs.kind = 1u;  // BOTTOM_LEVEL
    build.inputs.flags = 0u;
    build.inputs.num_descs = 1u;
    build.inputs.descs_layout = 0u;  // ARRAY
    build.inputs.descs = reinterpret_cast<uint64_t>(&geometry_desc);
    ShimObject self{};
    self.device = gpu.device;

    // The entry itself. No command list of the title's is available here, so the
    // builder records on the list it keeps, as it does for a title that has
    // none.
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    const bvh_gpu::GeometryReport report = bvh_gpu::LastGeometry();
    SX_REQUIRE(report.served);
    SX_REQUIRE(report.error.empty());
    // The build was handed four-byte indices, not the two-byte ones the console
    // descriptor named: this is Blocker 1.
    SX_REQUIRE(report.index_format == static_cast<uint32_t>(DXGI_FORMAT_R32_UINT));
    SX_REQUIRE(report.vertex_count == kVertexCount);
    // Both passes were the GPU form: the index clamp and the vertex copy.
    SX_REQUIRE(report.gpu_passes == 2u);
    SX_REQUIRE(!gpu.removed());
    std::printf(
        "[test_dxr_gpu_sanitize] shim build: DEFAULT-heap R16_UINT geometry built as R32_UINT "
        "over %u dispatches\n",
        report.gpu_passes);

    // The same entry with a geometry nobody recorded a vertex count for: the
    // indices cannot be read, so the count cannot be derived either, and the
    // geometry must be refused instead of clamped to vertex zero.
    ID3D12Resource* unknown_index =
        MakeBuffer(gpu.device, index_bytes, D3D12_HEAP_TYPE_DEFAULT,
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    SX_REQUIRE(unknown_index != nullptr);
    SX_REQUIRE(UploadToDefault(gpu, unknown_index, geometry.indices16.data(), index_bytes,
                               D3D12_RESOURCE_STATE_COMMON));
    bvh_gpu::Geometry().Add(unknown_index->GetGPUVirtualAddress(), unknown_index, index_bytes);
    bvh_gpu::GeometryEntry unknown_entry{};
    SX_REQUIRE(bvh_gpu::Geometry().Find(unknown_index->GetGPUVirtualAddress(), index_bytes,
                                        &unknown_entry));
    SX_REQUIRE(unknown_entry.vertex_count == 0u);

    geometry_desc.Triangles.IndexBuffer = unknown_index->GetGPUVirtualAddress();
    build.dest_va = 0x2A0001000ull;
    BwXboxBvhBuildSingle(&self, nullptr, &build, 0u, nullptr);
    const bvh_gpu::GeometryReport refused = bvh_gpu::LastGeometry();
    SX_REQUIRE(!refused.served);
    SX_REQUIRE(!refused.error.empty());
    SX_REQUIRE(refused.gpu_passes == 0u);
    SX_REQUIRE(!gpu.removed());
    std::printf("[test_dxr_gpu_sanitize] shim build: unrecorded vertex count refused (%s)\n",
                refused.error.c_str());

    // A vertex count of zero reaches the sanitizer as a refusal too, so a caller
    // that drives the dispatches itself cannot clamp to nothing either.
    bvh_gpu::Sanitizer sanitizer(gpu.device);
    std::string error;
    SX_REQUIRE(sanitizer.Prepare(&error));
    bvh_gpu::PassStats stats{};
    const bvh_gpu::BufferView clamped =
        sanitizer.ClampIndices(gpu.list, bvh_gpu::BufferView{unknown_index, 0, index_bytes},
                               bvh_gpu::IndexWidth::kU16, kIndexCount, 0u, &stats, &error);
    SX_REQUIRE(!clamped.valid());
    SX_REQUIRE(!stats.executed);
    SX_REQUIRE(!error.empty());
    SX_REQUIRE(sanitizer.last_error() == error);

    // A two-byte index buffer that ends inside the dword of its last index is
    // refused rather than read past the end of the geometry.
    std::string short_error;
    bvh_gpu::PassStats short_stats{};
    const bvh_gpu::BufferView short_source{unknown_index, 0, index_bytes - 1u};
    const bvh_gpu::BufferView short_clamped =
        sanitizer.ClampIndices(gpu.list, short_source, bvh_gpu::IndexWidth::kU16, kIndexCount,
                               kVertexCount, &short_stats, &short_error);
    SX_REQUIRE(kIndexCount % 2u == 0u);  // an even count reads whole dwords
    SX_REQUIRE(!short_clamped.valid());
    SX_REQUIRE(!short_error.empty());
    // An odd count whose source stops before the dword is refused for the same
    // reason.
    std::string odd_error;
    bvh_gpu::PassStats odd_stats{};
    const bvh_gpu::BufferView odd_source{unknown_index, 0, 4u};
    const bvh_gpu::BufferView odd_clamped =
        sanitizer.ClampIndices(gpu.list, odd_source, bvh_gpu::IndexWidth::kU16, 3u, kVertexCount,
                               &odd_stats, &odd_error);
    SX_REQUIRE(!odd_clamped.valid());
    SX_REQUIRE(!odd_error.empty());
    SX_REQUIRE(!gpu.removed());

    bvh_gpu::Geometry().Remove(unknown_index->GetGPUVirtualAddress());
    bvh_gpu::Geometry().Remove(index_buffer->GetGPUVirtualAddress());
    bvh_gpu::Geometry().Remove(vertex_buffer->GetGPUVirtualAddress());
    unknown_index->Release();
    index_buffer->Release();
    vertex_buffer->Release();
    bvh_gpu::HostDeviceOverride() = nullptr;
}

// The batched commands and the serialized round trip: two bottom-level
// structures recorded as one batch and submitted once, a top-level structure
// over them, then a structure serialized into the host's memory, rehydrated
// from those bytes into a fresh structure, and used by a top level of its own.
//
// The geometry is the same DEFAULT-heap two-byte index buffer the single build
// above uses, so the sanitization of a batched build runs as the GPU form and a
// whole batch shares one submission.
void RunBatchedRehydrateRoundTrip(Gpu& gpu, ID3D12Resource* index_buffer,
                                  ID3D12Resource* vertex_buffer,
                                  ID3D12Resource* index32_buffer) {
    bvh_gpu::HostDeviceOverride() = gpu.device;

    D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
    geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geometry.Triangles.IndexFormat = static_cast<DXGI_FORMAT>(kConsoleFormatR16Uint);
    geometry.Triangles.VertexFormat = static_cast<DXGI_FORMAT>(kConsoleFormatR32G32B32Float);
    geometry.Triangles.IndexCount = kIndexCount;
    geometry.Triangles.VertexCount = 0u;
    geometry.Triangles.IndexBuffer = index_buffer->GetGPUVirtualAddress();
    geometry.Triangles.VertexBuffer.StartAddress = vertex_buffer->GetGPUVirtualAddress();
    geometry.Triangles.VertexBuffer.StrideInBytes = kVertexStride;

    // The size a bottom-level structure of this geometry takes, asked of the
    // device with the buffers in the width the sanitized build hands it. The
    // answer depends on the triangle count and the flags, not on the addresses,
    // so it is the size a rehydrated structure has to be given.
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blas_inputs{};
    blas_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    blas_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    blas_inputs.NumDescs = 1u;
    D3D12_RAYTRACING_GEOMETRY_DESC host_geometry{geometry};
    host_geometry.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    host_geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    host_geometry.Triangles.IndexBuffer = index32_buffer->GetGPUVirtualAddress();
    blas_inputs.pGeometryDescs = &host_geometry;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blas_prebuild{};
    gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&blas_inputs, &blas_prebuild);
    SX_REQUIRE(blas_prebuild.ResultDataMaxSizeInBytes > 0);

    constexpr uint64_t kBlas0 = 0x2A0020000ull;
    constexpr uint64_t kBlas1 = 0x2A0021000ull;
    constexpr uint64_t kRehydrated = 0x2A0022000ull;
    constexpr uint64_t kTlas = 0x2A0023000ull;

    ShimObject self{};
    self.device = gpu.device;

    // 1. Two bottom-level structures in one batch, recorded on one command list
    //    and submitted once.
    std::vector<ShimBuildDesc> batch(2u);
    for (size_t i = 0; i < batch.size(); ++i) {
        ShimBuildDesc& build = batch[i];
        build.dest_va = (i == 0) ? kBlas0 : kBlas1;
        build.inputs.kind = 1u;  // BOTTOM_LEVEL
        build.inputs.flags = 0u;
        build.inputs.num_descs = 1u;
        build.inputs.descs_layout = 0u;  // ARRAY
        build.inputs.descs = reinterpret_cast<uint64_t>(&geometry);
    }
    BwXboxBvhBuildBatchedX(&self, nullptr, static_cast<uint32_t>(batch.size()), batch.data());
    SX_REQUIRE(!gpu.removed());
    const bvh_gpu::GeometryReport batched = bvh_gpu::LastGeometry();
    SX_REQUIRE(batched.served);
    SX_REQUIRE(batched.gpu_passes == 2u);
    SX_REQUIRE(batched.index_format == static_cast<uint32_t>(DXGI_FORMAT_R32_UINT));

    // 2. The serialized form of the first structure. A null buffer answers the
    //    size and writes nothing, which is how a title sizes its own memory.
    uint64_t serialized_bytes = 0;
    SX_REQUIRE(BwXboxBvhSerializeX(&self, kBlas0, nullptr, 0u, &serialized_bytes) == 0);
    SX_REQUIRE(serialized_bytes > 0u);
    std::vector<uint8_t> blob(static_cast<size_t>(serialized_bytes), 0u);
    uint64_t written = 0;
    SX_REQUIRE(BwXboxBvhSerializeX(&self, kBlas0, blob.data(), blob.size(), &written) == 0);
    SX_REQUIRE(written == serialized_bytes);
    SX_REQUIRE(!gpu.removed());
    // The bytes are the device's own serialized structure and not a zeroed
    // buffer, so what the rehydration below reads is what was written here.
    bool any_non_zero = false;
    for (const uint8_t byte : blob) {
        if (byte != 0u) {
            any_non_zero = true;
            break;
        }
    }
    SX_REQUIRE(any_non_zero);

    // 3. The same bytes rehydrated into a structure of their own.
    SX_REQUIRE(BwXboxBvhRehydrateFromBlobX(&self, kRehydrated, blob.data(), blob.size(),
                                           blas_prebuild.ResultDataMaxSizeInBytes) == 0);
    SX_REQUIRE(!gpu.removed());
    // A rehydrated structure serializes to the bytes it was rehydrated from, so
    // it is a structure and not a buffer the device refused to read.
    uint64_t rehydrated_bytes = 0;
    SX_REQUIRE(BwXboxBvhSerializeX(&self, kRehydrated, nullptr, 0u, &rehydrated_bytes) == 0);
    SX_REQUIRE(rehydrated_bytes == serialized_bytes);

    // 4. A top-level structure over the batch and the rehydrated structure, in
    //    one batched call: the instance addresses are the title's own, which the
    //    builder remaps to the host's structures.
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances(3u);
    const uint64_t guest_structures[3] = {kBlas0, kBlas1, kRehydrated};
    for (size_t i = 0; i < instances.size(); ++i) {
        D3D12_RAYTRACING_INSTANCE_DESC& instance = instances[i];
        std::memset(&instance, 0, sizeof(instance));
        instance.InstanceID = static_cast<UINT>(i);
        instance.InstanceMask = 0xFFu;
        instance.AccelerationStructure = guest_structures[i];
        instance.Transform[0][0] = 1.0f;
        instance.Transform[1][1] = 1.0f;
        instance.Transform[2][2] = 1.0f;
    }
    ShimBuildDesc tlas{};
    tlas.dest_va = kTlas;
    tlas.inputs.kind = 0u;  // TOP_LEVEL
    tlas.inputs.flags = 0u;
    tlas.inputs.num_descs = static_cast<uint32_t>(instances.size());
    tlas.inputs.descs_layout = 0u;
    tlas.inputs.descs = reinterpret_cast<uint64_t>(instances.data());
    BwXboxBvhBuildBatchedX(&self, nullptr, 1u, &tlas);
    SX_REQUIRE(!gpu.removed());
    uint64_t tlas_bytes = 0;
    SX_REQUIRE(BwXboxBvhSerializeX(&self, kTlas, nullptr, 0u, &tlas_bytes) == 0);
    SX_REQUIRE(tlas_bytes > 0u);

    std::printf(
        "[test_dxr_gpu_sanitize] batched round trip: 2 BLAS + 1 TLAS in two submissions, "
        "serialized %llu bytes rehydrated\n",
        static_cast<unsigned long long>(serialized_bytes));

    // 5. Discarding the structures releases them: the first call knows the
    //    address and the second does not.
    const uint64_t discarded[4] = {kBlas0, kBlas1, kRehydrated, kTlas};
    for (const uint64_t va : discarded) {
        SX_REQUIRE(BwXboxBvhDiscardX(&self, va) == 0);
        SX_REQUIRE(BwXboxBvhDiscardX(&self, va) != 0);
    }

    bvh_gpu::HostDeviceOverride() = nullptr;
}

// One real split pass: a clamp over more elements than one dispatch may cover,
// so the sanitizer has to record a second dispatch that starts where the first
// one stopped. The last index is out of bounds and lands on the vertex limit,
// which a second dispatch that never ran would leave at the zero the buffer
// started with.
void RunLargeDispatch(Gpu& gpu, bvh_gpu::Sanitizer& sanitizer) {
    const uint32_t groups = bvh_gpu::detail::kMaxThreadGroupsPerDispatch;
    // Two elements past one dispatch's coverage, and an even count so the
    // two-byte source is a whole number of dwords (an odd one that ends inside
    // its last dword is refused, which is the guard tested elsewhere).
    const uint32_t elements = groups * bvh_gpu::detail::kThreadsPerGroup + 2u;
    const uint32_t vertex_count = 8u;
    const uint64_t bytes = static_cast<uint64_t>(elements) * 2u;

    std::vector<uint16_t> indices(elements, 0u);
    indices[elements - 1u] = 0xFFFFu;  // past the last vertex: the clamp holds it
    indices[0] = 1u;
    ID3D12Resource* source = MakeBuffer(gpu.device, bytes, D3D12_HEAP_TYPE_DEFAULT,
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    SX_REQUIRE(source != nullptr);
    SX_REQUIRE(UploadToDefault(gpu, source, indices.data(), bytes, D3D12_RESOURCE_STATE_COMMON));

    std::string error;
    bvh_gpu::PassStats stats{};
    const bvh_gpu::BufferView clamped = sanitizer.ClampIndices(
        gpu.list, bvh_gpu::BufferView{source, 0u, bytes}, bvh_gpu::IndexWidth::kU16, elements,
        vertex_count, &stats, &error);
    SX_REQUIRE(clamped.valid());
    SX_REQUIRE(stats.executed);
    // Two dispatches, neither asking for more groups than D3D12 accepts.
    SX_REQUIRE(stats.dispatches == 2u);
    SX_REQUIRE(stats.thread_groups == groups);
    SX_REQUIRE(stats.elements == elements);
    SX_REQUIRE(gpu.Submit());
    SX_REQUIRE(!gpu.removed());

    // The first dispatch's first index was clamped where it was, and the tail - 
    // the only element the second dispatch covers - holds the limit and not the
    // zero the buffer was created with.
    std::vector<uint8_t> first =
        DownloadRange(gpu, clamped.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 0u, 4u);
    SX_REQUIRE(first.size() == 4u);
    uint32_t value = 0;
    std::memcpy(&value, first.data(), 4u);
    SX_REQUIRE(value == 1u);

    std::vector<uint8_t> tail =
        DownloadRange(gpu, clamped.resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                      static_cast<uint64_t>(elements - 1u) * 4u, 4u);
    SX_REQUIRE(tail.size() == 4u);
    std::memcpy(&value, tail.data(), 4u);
    SX_REQUIRE(value == vertex_count - 1u);
    SX_REQUIRE(!gpu.removed());
    std::printf("[test_dxr_gpu_sanitize] large pass: %u elements over %u dispatches, tail clamped\n",
                elements, stats.dispatches);

    clamped.resource->Release();
    source->Release();
}

}  // namespace

int main() {
    Gpu gpu;
    // The software adapter is how this runs on a host without a DXR device and
    // in a CI image: BLACKWALL_DXR_WARP=1 picks it.
    char warp_flag[8] = {};
    const bool want_warp =
        GetEnvironmentVariableA("BLACKWALL_DXR_WARP", warp_flag, sizeof(warp_flag)) > 0 &&
        warp_flag[0] == '1';
    const bool hardware = !want_warp && gpu.Create(false);
    if (!hardware) {
        SX_REQUIRE(gpu.Create(true));
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    const bool queried = SUCCEEDED(gpu.device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
    const bool has_dxr =
        queried && options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0;
    std::printf("[test_dxr_gpu_sanitize] %s device, DXR tier %u\n",
                hardware ? "hardware" : "warp",
                queried ? static_cast<unsigned>(options.RaytracingTier) : 0u);
    std::printf("[test_dxr_gpu_sanitize] D3D12 debug layer %s\n",
                gpu.debug_layer ? "on" : "not available");

    // 0. The dispatch plan, before anything is dispatched: a geometry larger
    //    than one dispatch may cover is split rather than recorded as a
    //    dispatch D3D12 rejects.
    RunDispatchPlanChecks();
    // 1. The programs: assembled, validated with dxil.dll when it is there,
    //    and turned into pipeline states.
    bvh_gpu::Sanitizer sanitizer(gpu.device);
    std::string error;
    SX_REQUIRE(sanitizer.supported());
    SX_REQUIRE(sanitizer.Prepare(&error));
    SX_REQUIRE(sanitizer.prepared());
    // #356: the sanitizer no longer runs the validator on its own path, so its
    // in-process verdict flags stay clear unless the debug switch asks for
    // them.  That is an assertion, not a fallback: the old one here was
    // `!available() || passed()`, which the switch being off satisfied
    // vacuously and which made the printout below claim a missing dxil.dll on a
    // host that has one.
    if (blackwall::dxil::RuntimeDxilValidationEnabled()) {
        SX_REQUIRE(!sanitizer.validation_available() || sanitizer.validation_passed());
    } else {
        SX_REQUIRE(!sanitizer.validation_available());
        SX_REQUIRE(!sanitizer.validation_passed());
    }
    // The containers themselves are judged offline, which is where the verdict
    // lives now: the same code that built them for the pipeline states is asked
    // for the same bytes again and dxil.dll answers for those.
    std::string dxil_error;
    const ContainerVerdict dxil = JudgeSanitizeContainers(&dxil_error);
    if (dxil == ContainerVerdict::kRefused) {
        std::printf("[test_dxr_gpu_sanitize] dxil.dll refused a sanitize container: %s\n",
                    dxil_error.c_str());
    }
    SX_REQUIRE(dxil != ContainerVerdict::kRefused);
    std::printf("[test_dxr_gpu_sanitize] programs prepared, %s\n",
                dxil == ContainerVerdict::kValidated
                    ? "dxil.dll validated the three sanitize containers offline"
                    : "dxil.dll not found, the containers are judged by their pipeline states");

    // 2. The geometry, in DEFAULT heaps: the CPU never maps them.
    Geometry geometry;
    geometry.Build();
    const uint64_t index16_bytes = static_cast<uint64_t>(kIndexCount) * 2u;
    const uint64_t index32_bytes = static_cast<uint64_t>(kIndexCount) * 4u;
    const uint64_t vertex_bytes = static_cast<uint64_t>(kVertexCount) * kVertexStride;
    ID3D12Resource* index16_buffer = MakeBuffer(gpu.device, index16_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                                D3D12_RESOURCE_STATE_COMMON,
                                                D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* index32_buffer = MakeBuffer(gpu.device, index32_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                                D3D12_RESOURCE_STATE_COMMON,
                                                D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* vertex_buffer = MakeBuffer(gpu.device, vertex_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                               D3D12_RESOURCE_STATE_COMMON,
                                               D3D12_RESOURCE_FLAG_NONE);
    SX_REQUIRE(index16_buffer != nullptr);
    SX_REQUIRE(index32_buffer != nullptr);
    SX_REQUIRE(vertex_buffer != nullptr);
    SX_REQUIRE(UploadToDefault(gpu, index16_buffer, geometry.indices16.data(), index16_bytes,
                               D3D12_RESOURCE_STATE_COMMON));
    SX_REQUIRE(UploadToDefault(gpu, index32_buffer, geometry.indices32.data(), index32_bytes,
                               D3D12_RESOURCE_STATE_COMMON));
    SX_REQUIRE(UploadToDefault(gpu, vertex_buffer, geometry.vertices.data(), vertex_bytes,
                               D3D12_RESOURCE_STATE_COMMON));

    // The geometry is recorded where the builder looks for a geometry it
    // cannot read, with the vertex count its indices are clamped to.
    bvh_gpu::Geometry().Add(index16_buffer->GetGPUVirtualAddress(), index16_buffer, index16_bytes,
                            kVertexCount);
    bvh_gpu::Geometry().Add(index32_buffer->GetGPUVirtualAddress(), index32_buffer, index32_bytes,
                            kVertexCount);
    bvh_gpu::Geometry().Add(vertex_buffer->GetGPUVirtualAddress(), vertex_buffer, vertex_bytes,
                            kVertexCount);
    SX_REQUIRE(bvh_gpu::Geometry().size() == 3u);
    bvh_gpu::GeometryEntry recorded{};
    SX_REQUIRE(bvh_gpu::Geometry().Find(vertex_buffer->GetGPUVirtualAddress(), vertex_bytes,
                                        &recorded));
    SX_REQUIRE(recorded.vertex_count == kVertexCount);
    SX_REQUIRE(recorded.view().resource == vertex_buffer);

    const bvh_gpu::BufferView index16_source{index16_buffer, 0, index16_bytes};
    const bvh_gpu::BufferView index32_source{index32_buffer, 0, index32_bytes};
    const bvh_gpu::BufferView vertex_source{vertex_buffer, 0, vertex_bytes};
    const Sanitized sanitized =
        RunSanitization(gpu, sanitizer, index16_source, index32_source, vertex_source, geometry);

    // 2b. One real pass that has to be split across two dispatches, so the
    //     plan's arithmetic is exercised by a dispatch and not only by the
    //     plan itself.
    RunLargeDispatch(gpu, sanitizer);

    // 3. The live structure round trip, where the device has DXR.
    unsigned skipped_parts = 0;
    if (has_dxr) {
        RunStructureRoundTrip(gpu, sanitized.vertices, sanitized.indices32);
    } else {
        blackwall::test::ReportSkippedPart("test_dxr_gpu_sanitize", "structure-round-trip",
                                           "the device reports no DXR");
        ++skipped_parts;
    }

    // 4. The shim's own entry, driven with the geometry both review blockers
    //    were about: a DEFAULT-heap two-byte index buffer. A structure build
    //    needs DXR, so this step is skipped with the round trip on a device
    //    without it.
    if (has_dxr) {
        RunShimBuild(gpu, geometry);
        // 4b. The batched commands and the serialized round trip over the same
        //     DEFAULT-heap geometry.
        RunBatchedRehydrateRoundTrip(gpu, index16_buffer, vertex_buffer, index32_buffer);
    } else {
        blackwall::test::ReportSkippedPart("test_dxr_gpu_sanitize", "shim-build",
                                           "the device reports no DXR");
        ++skipped_parts;
    }
    if (skipped_parts != 0) {
        blackwall::test::ReportSkipSummary("test_dxr_gpu_sanitize", 5u - skipped_parts,
                                           skipped_parts);
    }

    bvh_gpu::Geometry().Clear();
    sanitized.vertices->Release();
    sanitized.indices16->Release();
    sanitized.indices32->Release();
    index16_buffer->Release();
    index32_buffer->Release();
    vertex_buffer->Release();

    // The debug layer, where the host has one, is what turns a barrier or a
    // resource state the run got wrong into a message: corruption is the
    // severity that means the run could not be trusted, an error is reported.
    gpu.CountDebugMessages();
    SX_REQUIRE(gpu.debug_corruptions == 0u);
    if (gpu.debug_layer) {
        std::printf("[test_dxr_gpu_sanitize] debug layer: %u errors (the deliberate Map refusals "
                    "included), %u corruption messages\n",
                    gpu.debug_errors, gpu.debug_corruptions);
    }

    std::printf("[test_dxr_gpu_sanitize] PASSED (dxr=%s, dxil=%s, in-process verdict=%s)\n",
                has_dxr ? "round trip" : "skipped",
                dxil == ContainerVerdict::kValidated ? "validated offline" : "absent",
                sanitizer.validation_available() ? "asked for and taken" : "off by default");
}

#else

int main() {
    return blackwall::test::ReportSkip("test_dxr_gpu_sanitize", "not a Windows host");
}

#endif  // _WIN32
