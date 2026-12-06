// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage D4: the GPU sanitization of a geometry the CPU cannot read, and a live
// acceleration structure round trip over it.
//
// The test drives the code the shim runs (`src/shims/xbox_bvh_builder_gpu.h`)
// against a real device and checks, in this order:
//
//   1. the two programs are assembled as DXIL, accepted by the system
//      dxil.dll when it is installed, and turned into pipeline states;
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

// Copies `length` bytes of `source` into a readback heap and hands them back.
std::vector<uint8_t> Download(Gpu& gpu, ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                              uint64_t length) {
    std::vector<uint8_t> out;
    ID3D12Resource* readback = MakeBuffer(gpu.device, length, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_FLAG_NONE);
    if (readback == nullptr) return out;
    Transition(gpu.list, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.list->CopyBufferRegion(readback, 0, source, 0, length);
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
// that a position component that is a NaN or an infinity reads as zero.
std::vector<float> ExpectedScrubbedVertices(const std::vector<float>& vertices) {
    std::vector<float> out = vertices;
    for (size_t v = 0; v + 3u < out.size(); v += 4u) {
        for (size_t c = 0; c < 3u; ++c) {
            const float value = out[v + c];
            const uint32_t magnitude = BitsFromFloat(value) & 0x7FFFFFFFu;
            if (magnitude >= 0x7F800000u) {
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
    // The scrub is real: the source carried an infinity and a NaN, and the
    // copy does not.
    SX_REQUIRE(BitsFromFloat(expected_vertices[1u * 4u + 1u]) == 0u);
    SX_REQUIRE(BitsFromFloat(expected_vertices[3u * 4u + 2u]) == 0u);
    SX_REQUIRE(BitsFromFloat(geometry.vertices[1u * 4u + 1u]) == 0x7F800000u);
    SX_REQUIRE(BitsFromFloat(geometry.vertices[3u * 4u + 2u]) == 0x7FC00001u);
    // The colour dword of the scrubbed vertices came through untouched.
    for (uint32_t v = 0; v < kVertexCount; ++v) {
        uint32_t colour = 0;
        std::memcpy(&colour, read_vertices.data() + static_cast<size_t>(v) * kVertexStride + 12u,
                    4u);
        SX_REQUIRE(colour == BitsFromFloat(geometry.vertices[static_cast<size_t>(v) * 4u + 3u]));
    }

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

    // 1. The programs: assembled, validated with dxil.dll when it is there,
    //    and turned into pipeline states.
    bvh_gpu::Sanitizer sanitizer(gpu.device);
    std::string error;
    SX_REQUIRE(sanitizer.supported());
    SX_REQUIRE(sanitizer.Prepare(&error));
    SX_REQUIRE(sanitizer.prepared());
    SX_REQUIRE(!sanitizer.validation_available() || sanitizer.validation_passed());
    std::printf("[test_dxr_gpu_sanitize] programs prepared, dxil.dll %s\n",
                sanitizer.validation_available() ? "accepted both containers"
                                                 : "was not installed");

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

    // 3. The live structure round trip, where the device has DXR.
    if (has_dxr) {
        RunStructureRoundTrip(gpu, sanitized.vertices, sanitized.indices32);
    } else {
        std::printf(
            "[test_dxr_gpu_sanitize] SKIP the structure round trip: the device reports no DXR\n");
    }

    bvh_gpu::Geometry().Clear();
    sanitized.vertices->Release();
    sanitized.indices16->Release();
    sanitized.indices32->Release();
    index16_buffer->Release();
    index32_buffer->Release();
    vertex_buffer->Release();

    std::printf("[test_dxr_gpu_sanitize] PASSED (dxr=%s, dxil=%s)\n",
                has_dxr ? "round trip" : "skipped",
                sanitizer.validation_passed() ? "validated" : "not installed");
}

#else

int main() {
    std::printf("[test_dxr_gpu_sanitize] SKIPPED: not a Windows host\n");
    return 0;
}

#endif  // _WIN32
