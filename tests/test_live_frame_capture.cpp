// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #628: the live frame capture of the D3D12.X shim.
//
// The first half needs no device: the capture byte cap drops the rest of a
// frame with the named cap line instead of growing without limit, the per
// resource cap bounds one snapshot, a capped capture still reads back and
// replays the records that fit, the second frame lands beside the first, and a
// capture that is switched off opens no frame and writes no file.
//
// The second half drives a synthetic title through the guest COM path on WARP:
// an empty root signature, a vertex and a pixel shader compiled to DXBC, an
// upload heap vertex buffer and index buffer, and two indexed triangle draws.
// With the switch unset the submission writes no capture; armed, the same
// submission writes one, `ReadCapture` accepts it, and `Replay` gives the same
// framebuffer and storage hash as a reference capture built from the same
// vertices, indices, pipeline digests and calls.

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <fstream>
#include <iostream>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <d3d12.h>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/frame_replay.h"
#include "blackwall/gpu/live_frame_capture.h"
#include "blackwall/gpu/shader_ir.h"

// Issue #1000: thread-local allocation counting for the recorder hot path. Only
// the thread that arms the flag counts, so the background formatter thread of
// the CPU recorder (a different executable) and this test's own setup never
// contribute.
namespace {
thread_local bool t_count_allocations = false;
thread_local std::size_t t_allocations = 0;
}  // namespace

void* operator new(std::size_t size) {
    if (t_count_allocations) ++t_allocations;
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace capture = blackwall::gpu::capture;
namespace replay = blackwall::gpu::replay;
using capture::Frame;
using replay::FrameResult;
using capture::LiveFrameCapture;
using capture::PipelineSnapshot;
using capture::GpuBurstFlightRecorder;
using capture::Recorder;
using capture::ResourceKind;

#define SX_CHECK(cond)                                                    \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::cerr << "[test_live_frame_capture] FAILED: " #cond       \
                      << " at line " << __LINE__ << "\n";                 \
            return 1;                                                     \
        }                                                                 \
    } while (0)

namespace {

// The two triangles every case here draws, in the reference vertex layout the
// replay model reads: clip space x, y, z, w and the colour rgb. Six vertices,
// six indices, two indexed draws of three.
constexpr float kVertices[6][7] = {
    {-1.0f, -1.0f, 0.25f, 1.0f, 1.0f, 0.0f, 0.0f},
    {0.0f, -1.0f, 0.25f, 1.0f, 0.0f, 1.0f, 0.0f},
    {-1.0f, 1.0f, 0.25f, 1.0f, 0.0f, 0.0f, 1.0f},
    {0.0f, -1.0f, 0.25f, 1.0f, 1.0f, 1.0f, 0.0f},
    {1.0f, -1.0f, 0.25f, 1.0f, 0.0f, 1.0f, 1.0f},
    {0.0f, 1.0f, 0.25f, 1.0f, 1.0f, 0.0f, 1.0f},
};
constexpr std::uint32_t kIndices[6] = {0, 1, 2, 3, 4, 5};

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::filesystem::path ScratchDirectory(const char* tag) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("blackwall_live_capture_" + std::string(tag));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// ---------------------------------------------------------------------------
// The byte cap, the per-resource cap and the switch, with no device
// ---------------------------------------------------------------------------
int TestCaptureCaps() {
    const std::filesystem::path dir = ScratchDirectory("caps");
    const std::filesystem::path path = dir / "frame.capture";

    // Switch off: no frame opens, no resource is copied and no file is written.
    {
        LiveFrameCapture::Config off;
        off.frames = 0;
        off.path = path.string();
        LiveFrameCapture none(off);
        none.SetFrameSize(8, 8);
        SX_CHECK(!none.Wants());
        SX_CHECK(none.AddResource(1, ResourceKind::kVertexBuffer, "vb", kVertices, sizeof(kVertices)) == 0);
        none.SetPipelineState(7);
        none.DrawIndexedInstanced(3, 1, 0, 0, 0);
        SX_CHECK(none.frame().calls.empty());
        none.FinishFrame();
        SX_CHECK(none.summary().frames == 0);
        SX_CHECK(!std::filesystem::exists(path));
    }

    LiveFrameCapture::Config config;
    config.frames = 2;
    config.path = path.string();
    config.byte_cap = 1600;
    config.resource_cap = 32;
    LiveFrameCapture capture(config);
    capture.SetFrameSize(8, 8);
    capture.SetClearColor(0.25f, 0.5f, 0.75f, 1.0f);
    capture.NoteVertexStride(28);
    const std::uint32_t vb =
        capture.AddResource(11, ResourceKind::kVertexBuffer, "vb", kVertices, sizeof(kVertices));
    const std::uint32_t ib =
        capture.AddResource(12, ResourceKind::kIndexBuffer, "ib", kIndices, sizeof(kIndices));
    SX_CHECK(vb != 0 && ib != 0);
    capture.SetPipelineState(1);
    constexpr int kDraws = 40;
    for (int i = 0; i < kDraws; ++i) capture.DrawIndexedInstanced(3, 1, 0, 0, 0);
    SX_CHECK(capture.summary().frames == 0);
    capture.FinishFrame();

    SX_CHECK(capture.summary().frames == 1);
    SX_CHECK(capture.summary().capped);
    const std::string text = ReadText(path);
    SX_CHECK(!text.empty());
    SX_CHECK(text.size() <= config.byte_cap);
    SX_CHECK(text.find("# capture-capped reason=byte-cap cap=1600 dropped=") != std::string::npos);
    SX_CHECK(capture.summary().bytes == text.size());
    Frame frame;
    std::string error;
    SX_CHECK(capture::ReadCapture(text, &frame, &error));
    SX_CHECK(error.empty());
    SX_CHECK(frame.resources.size() == 2);
    SX_CHECK(frame.resources[0].bytes.size() == config.resource_cap);
    SX_CHECK(frame.calls.size() < static_cast<std::size_t>(kDraws) + 1);
    const FrameResult result = replay::Replay(frame);
    SX_CHECK(result.complete);
    SX_CHECK(result.draws >= 1 && result.draws < static_cast<std::uint32_t>(kDraws));

    // The second frame lands at path.2; a third is refused by the frame limit.
    capture.DrawIndexedInstanced(3, 1, 0, 0, 0);
    capture.FinishFrame();
    SX_CHECK(capture.summary().frames == 2);
    SX_CHECK(std::filesystem::exists(path.string() + ".2"));
    SX_CHECK(!capture.Wants());
    capture.DrawIndexedInstanced(3, 1, 0, 0, 0);
    capture.FinishFrame();
    SX_CHECK(capture.summary().frames == 2);
    SX_CHECK(!std::filesystem::exists(path.string() + ".3"));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return 0;
}

// Issue #1018: concurrent shim calls and frame boundary calls share the
// capture through its mutex, with no crash and a bounded summary.
int TestConcurrentCaptureCalls() {
    const std::filesystem::path dir = ScratchDirectory("concurrent");
    const std::filesystem::path path = dir / "frame.capture";
    LiveFrameCapture::Config config;
    config.frames = 8;
    config.path = path.string();
    config.byte_cap = 4 * 1024 * 1024;
    config.resource_cap = 32;
    LiveFrameCapture capture(config);
    capture.SetFrameSize(16, 16);

    const std::uint8_t bytes[32] = {};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&capture, &bytes, t]() {
            for (int i = 0; i < 80; ++i) {
                capture.Wants();
                capture.SetFrameSize(16, 16);
                capture.SetClearColor(0.1f, 0.2f, 0.3f, 1.0f);
                capture.NoteVertexStride(12);
                PipelineSnapshot snapshot{};
                snapshot.vertex_stride = 12;
                capture.RegisterPipeline(static_cast<std::uint64_t>(t * 32 + (i % 8)), snapshot);
                capture.SetPipelineState(static_cast<std::uint64_t>(i % 6));
                capture.SetGraphicsRootDescriptorTable(0, 1, 2, capture::DescriptorKind::kShaderResource);
                const std::uint32_t constants[4] = {1u, 2u, 3u, 4u};
                capture.SetGraphicsRoot32BitConstants(1, 0, constants, 4);
                capture.AddResource(static_cast<std::uint64_t>(t * 1000 + (i % 32)),
                                    ResourceKind::kVertexBuffer, "vb", bytes, sizeof(bytes));
                capture.DrawIndexedInstanced(3, 1, 0, 0, 0);
                capture.Dispatch(1, 1, 1);
                capture.ExecuteIndirect(capture::IndirectKind::kDraw, 0, 0, 1, 16);
                capture.DispatchMesh(1, 1, 1);
                capture.CopyBufferRegion(0, 0, 1, 0, 4);
                capture.SetMarker("worker");
                (void)capture.recording();
                (void)capture.summary();
                (void)capture.frame();
                if ((i % 11) == 0) capture.FinishFrame();
            }
        });
    }
    for (std::thread& worker : workers) worker.join();
    capture.DrawIndexedInstanced(3, 1, 0, 0, 0);
    capture.FinishFrame();
    const capture::LiveCaptureSummary summary = capture.summary();
    SX_CHECK(summary.frames <= config.frames);
    SX_CHECK(summary.frames >= 1u);
    SX_CHECK(summary.records > 0u);
    std::string text;
    for (unsigned f = 1; f <= summary.frames; ++f) {
        const std::filesystem::path target =
            f == 1 ? path : std::filesystem::path(path.string() + "." + std::to_string(f));
        SX_CHECK(std::filesystem::exists(target));
        if (f == 1) text = ReadText(target);
    }
    SX_CHECK(!text.empty());
    Frame parsed;
    std::string error;
    SX_CHECK(capture::ReadCapture(text, &parsed, &error));
    SX_CHECK(error.empty());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return 0;
}

// ---------------------------------------------------------------------------
// The synthetic title through the D3D12.X shim
// ---------------------------------------------------------------------------
#if defined(_WIN32)
template <typename... Args>
intptr_t CallGuest(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kGuestRelease = 2;
constexpr int kGuestResMap = 8;
constexpr int kGuestResUnmap = 9;
constexpr int kGuestResGetGpuVa = 11;
constexpr int kGuestDevCreateCommandQueue = 8;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateGraphicsPipelineState = 10;
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestDevCreateCommittedResource = 27;
constexpr int kGuestDevCreateFence = 36;
constexpr int kAllocReset = 8;
constexpr int kListClose = 9;
constexpr int kListReset = 10;
constexpr int kListDrawIndexedInstanced = 13;
constexpr int kListIASetPrimitiveTopology = 20;
constexpr int kListRSSetViewports = 21;
constexpr int kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25;
constexpr int kListSetGraphicsRootSignature = 34;
constexpr int kListIASetIndexBuffer = 47;
constexpr int kListIASetVertexBuffers = 48;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 16;
constexpr int kFenceSetEventOnCompletion = 9;

struct Live {
    uint64_t handle = 0;
    void* guest_device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* root_sig = nullptr;
    void* pso = nullptr;
    void* vertex_buffer = nullptr;
    void* index_buffer = nullptr;
    void* fence = nullptr;
    uint64_t fence_value = 0;
    std::vector<uint8_t> vs_dxbc;
    std::vector<uint8_t> ps_dxbc;
};

void* CreateUploadBuffer(Live& live, const void* data, uint32_t bytes) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes < 64 ? 64 : bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* resource = nullptr;
    if (CallGuest(live.guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                  uintptr_t{D3D12_RESOURCE_STATE_GENERIC_READ}, static_cast<void*>(nullptr),
                  static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    void* mapped = nullptr;
    if (CallGuest(resource, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr), &mapped) != 0 ||
        mapped == nullptr) {
        CallGuest(resource, kGuestRelease);
        return nullptr;
    }
    std::memcpy(mapped, data, bytes);
    CallGuest(resource, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr), uintptr_t{0});
    return resource;
}

bool CreateRootSignature(Live& live) {
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    void* blob = nullptr;
    void* err = nullptr;
    if (D3D12XsSerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err) < 0 ||
        !blob) {
        return false;
    }
    auto* as_blob = static_cast<ID3DBlob*>(blob);
    const intptr_t hr = CallGuest(live.guest_device, kGuestDevCreateRootSignature, uintptr_t{0},
                                  as_blob->GetBufferPointer(), as_blob->GetBufferSize(),
                                  static_cast<void*>(nullptr), &live.root_sig);
    as_blob->Release();
    if (err) static_cast<ID3DBlob*>(err)->Release();
    return hr == 0 && live.root_sig != nullptr;
}

bool CreatePipeline(Live& live) {
    const std::string vs_source = R"(
        struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
        VSOut main(uint vid : SV_VertexID) {
            float2 p[3] = { float2(-0.7, -0.7), float2(0.7, -0.7), float2(0.0, 0.7) };
            VSOut o;
            o.pos = float4(p[vid % 3u], 0.5, 1.0);
            o.col = float4(1.0, 0.5, 0.25, 1.0);
            return o;
        }
    )";
    const std::string ps_source = R"(
        struct PSIn { float4 pos : SV_POSITION; float4 col : COLOR0; };
        float4 main(PSIn input) : SV_TARGET { return input.col; }
    )";
    if (!blackwall::CompileHlslToDxbc(vs_source, "main", "vs_5_1", live.vs_dxbc).ok()) return false;
    if (!blackwall::CompileHlslToDxbc(ps_source, "main", "ps_5_1", live.ps_dxbc).ok()) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(live.root_sig);
    desc.VS = {live.vs_dxbc.data(), live.vs_dxbc.size()};
    desc.PS = {live.ps_dxbc.data(), live.ps_dxbc.size()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.SampleMask = 0xFFFFFFFFu;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthEnable = FALSE;
    desc.DepthStencilState.StencilEnable = FALSE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 0;
    desc.SampleDesc.Count = 1;
    return CallGuest(live.guest_device, kGuestDevCreateGraphicsPipelineState, &desc,
                     static_cast<void*>(nullptr), &live.pso) == 0 &&
           live.pso != nullptr;
}

bool RecordAndSubmit(Live& live) {
    void* lists[1] = {live.list};
    if (CallGuest(live.queue, kQueueExecuteCommandLists, uintptr_t{1}, lists, uintptr_t{0}) != 0) {
        std::cerr << "[test_live_frame_capture] execute command lists failed\n";
        return false;
    }
    live.fence_value += 1;
    const intptr_t signaled =
        CallGuest(live.queue, kQueueSignal, live.fence, live.fence_value, uintptr_t{0});
    if (signaled != 0) {
        std::cerr << "[test_live_frame_capture] queue signal failed: " << signaled << "\n";
        return false;
    }
    const intptr_t waited = CallGuest(live.fence, kFenceSetEventOnCompletion, live.fence_value,
                                      uintptr_t{0}, uintptr_t{0});
    if (waited != 0) {
        std::cerr << "[test_live_frame_capture] fence wait failed: " << waited << "\n";
        return false;
    }
    return true;
}

// One submission of the two indexed triangles through the guest command list.
// A freshly created list is already open, so only a later recording resets.
bool RecordTwoTriangles(Live& live, bool reset) {
    const auto step = [](intptr_t hr, const char* what) {
        if (hr == 0) return true;
        std::cerr << "[test_live_frame_capture] " << what << " returned " << hr << "\n";
        return false;
    };
    if (reset &&
        (!step(CallGuest(live.allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}),
               "allocator reset") ||
         !step(CallGuest(live.list, kListReset, reinterpret_cast<uintptr_t>(live.allocator),
                         uintptr_t{0}, uintptr_t{0}),
               "list reset"))) {
        return false;
    }
    const uint64_t vb_va = static_cast<uint64_t>(
        CallGuest(live.vertex_buffer, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    const uint64_t ib_va = static_cast<uint64_t>(
        CallGuest(live.index_buffer, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    if (vb_va == 0 || ib_va == 0) return false;
    D3D12_VERTEX_BUFFER_VIEW vb_view{};
    vb_view.BufferLocation = vb_va;
    vb_view.SizeInBytes = sizeof(kVertices);
    vb_view.StrideInBytes = 28;
    D3D12_INDEX_BUFFER_VIEW ib_view{};
    ib_view.BufferLocation = ib_va;
    ib_view.SizeInBytes = sizeof(kIndices);
    ib_view.Format = DXGI_FORMAT_R32_UINT;
    D3D12_VIEWPORT viewport{0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, 16, 16};
    if (!step(CallGuest(live.list, kListSetGraphicsRootSignature, live.root_sig, uintptr_t{0},
                        uintptr_t{0}),
              "set graphics root signature") ||
        !step(CallGuest(live.list, kListIASetPrimitiveTopology,
                        uintptr_t{D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}, uintptr_t{0},
                        uintptr_t{0}),
              "set topology") ||
        !step(CallGuest(live.list, kListRSSetViewports, uintptr_t{1}, &viewport, uintptr_t{0}),
              "set viewport") ||
        !step(CallGuest(live.list, kListRSSetScissorRects, uintptr_t{1}, &scissor, uintptr_t{0}),
              "set scissor") ||
        !step(CallGuest(live.list, kListIASetVertexBuffers, uintptr_t{0}, uintptr_t{1}, &vb_view,
                        uintptr_t{0}),
              "set vertex buffer") ||
        !step(CallGuest(live.list, kListIASetIndexBuffer, &ib_view, uintptr_t{0}, uintptr_t{0}),
              "set index buffer") ||
        !step(CallGuest(live.list, kListSetPipelineState, live.pso), "set pipeline state") ||
        !step(CallGuest(live.list, kListDrawIndexedInstanced, uintptr_t{3}, uintptr_t{1},
                        uintptr_t{0}, uintptr_t{0}, uintptr_t{0}),
              "draw 1") ||
        !step(CallGuest(live.list, kListDrawIndexedInstanced, uintptr_t{3}, uintptr_t{1},
                        uintptr_t{3}, uintptr_t{0}, uintptr_t{0}),
              "draw 2") ||
        !step(CallGuest(live.list, kListClose), "close") ||
        !step(RecordAndSubmit(live) ? 0 : -1, "submit")) {
        return false;
    }
    return true;
}

int TestLiveShimCapture() {
    const std::filesystem::path dir = ScratchDirectory("shim");
    const std::filesystem::path path = dir / "shim.capture";
    // Off: the frames switch is unset while the path is named, and nothing is written.
    _putenv_s("BLACKWALL_CAPTURE_FRAMES", "");
    _putenv_s("BLACKWALL_CAPTURE_PATH", path.string().c_str());

    Live live;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK(D3D12XboxCreateSyntheticDevice(&params, &live.handle) == 0);
    SX_CHECK(D3D12XboxCreateGuestDevice(live.handle, &live.guest_device) == 0);
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateCommandQueue, &queue_desc,
                       static_cast<void*>(nullptr), &live.queue) == 0);
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateCommandAllocator,
                       uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                       &live.allocator) == 0);
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                       uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, live.allocator,
                       static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                       &live.list) == 0);
    SX_CHECK(CallGuest(live.guest_device, kGuestDevCreateFence, uintptr_t{0},
                       uintptr_t{D3D12_FENCE_FLAG_NONE}, static_cast<void*>(nullptr),
                       &live.fence) == 0);
    SX_CHECK(CreateRootSignature(live));
    SX_CHECK(CreatePipeline(live));
    live.vertex_buffer = CreateUploadBuffer(live, kVertices, sizeof(kVertices));
    live.index_buffer = CreateUploadBuffer(live, kIndices, sizeof(kIndices));
    SX_CHECK(live.vertex_buffer != nullptr && live.index_buffer != nullptr);

    // Off: the same submission runs and leaves no capture behind.
    SX_CHECK(RecordTwoTriangles(live, /*reset=*/false));
    SX_CHECK(!std::filesystem::exists(path));

    // Armed: the same submission writes one capture. The state is rebuilt now
    // that the switch is on, because a pipeline snapshot is pinned when the
    // state is created, as a run started with the switch armed creates it.
    _putenv_s("BLACKWALL_CAPTURE_FRAMES", "1");
    CallGuest(live.pso, kGuestRelease);
    live.pso = nullptr;
    SX_CHECK(CreatePipeline(live));
    SX_CHECK(RecordTwoTriangles(live, /*reset=*/true));
    const std::string text = ReadText(path);
    SX_CHECK(!text.empty());

    Frame captured;
    std::string error;
    SX_CHECK(capture::ReadCapture(text, &captured, &error));
    SX_CHECK(error.empty());
    SX_CHECK(captured.width == 16 && captured.height == 16);
    const FrameResult live_result = replay::Replay(captured);
    SX_CHECK(live_result.complete);
    SX_CHECK(live_result.draws == 2u);

    // The reference capture of the same calls, built through the recorder.
    Recorder recorder;
    recorder.BeginFrame("live-frame", 16, 16);
    recorder.AddResource(ResourceKind::kVertexBuffer, "vb", kVertices, sizeof(kVertices));
    recorder.AddResource(ResourceKind::kIndexBuffer, "ib", kIndices, sizeof(kIndices));
    PipelineSnapshot pipeline;
    pipeline.shaders.vertex_digest = capture::ShaderDigest(live.vs_dxbc.data(), live.vs_dxbc.size());
    pipeline.shaders.pixel_digest = capture::ShaderDigest(live.ps_dxbc.data(), live.ps_dxbc.size());
    pipeline.topology = 4;
    pipeline.vertex_stride = 28;
    const std::uint32_t pipeline_id = recorder.AddPipeline(pipeline);
    recorder.SetPipelineState(pipeline_id);
    recorder.DrawIndexedInstanced(3, 1, 0, 0, 0);
    recorder.DrawIndexedInstanced(3, 1, 3, 0, 0);
    recorder.Finish();
    const FrameResult reference = replay::Replay(recorder.frame());
    SX_CHECK(reference.draws == 2u);
    SX_CHECK(live_result.framebuffer_hash == reference.framebuffer_hash);
    SX_CHECK(live_result.storage_hash == reference.storage_hash);
    FrameResult cleared;
    replay::FillWithClear(&cleared, captured);
    SX_CHECK(live_result.framebuffer_hash != cleared.framebuffer_hash);

    _putenv_s("BLACKWALL_CAPTURE_FRAMES", "");
    if (live.fence) CallGuest(live.fence, kGuestRelease);
    if (live.pso) CallGuest(live.pso, kGuestRelease);
    if (live.root_sig) CallGuest(live.root_sig, kGuestRelease);
    if (live.list) CallGuest(live.list, kGuestRelease);
    if (live.allocator) CallGuest(live.allocator, kGuestRelease);
    if (live.queue) CallGuest(live.queue, kGuestRelease);
    if (live.vertex_buffer) CallGuest(live.vertex_buffer, kGuestRelease);
    if (live.index_buffer) CallGuest(live.index_buffer, kGuestRelease);
    if (live.guest_device) CallGuest(live.guest_device, kGuestRelease);
    if (live.handle) D3D12XboxDestroyDevice(live.handle);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return 0;
}
#endif

// ---------------------------------------------------------------------------
// Issue #1000: the 4-frame burst GPU flight recorder, device-free
// ---------------------------------------------------------------------------
int TestGpuFlightRecorder() {
    SX_CHECK(!capture::GpuFlightRecorderSwitchOn(nullptr));
    SX_CHECK(!capture::GpuFlightRecorderSwitchOn(""));
    SX_CHECK(!capture::GpuFlightRecorderSwitchOn("0"));
    SX_CHECK(!capture::GpuFlightRecorderSwitchOn("true"));
    SX_CHECK(!capture::GpuFlightRecorderSwitchOn("01"));
    SX_CHECK(capture::GpuFlightRecorderSwitchOn("1"));

    // Idle: switch off and no anomaly burst window. Notes are ignored, allocate
    // nothing and leave the recorder idle.
    GpuBurstFlightRecorder idle;
    SX_CHECK(!idle.active());
    // The allocation counter itself is live: a deliberate heap allocation on
    // this thread is counted, so a zero reading below is a real measurement.
    t_allocations = 0;
    t_count_allocations = true;
    {
        std::string deliberate(256, 'x');
        SX_CHECK(!deliberate.empty());
    }
    t_count_allocations = false;
    SX_CHECK(t_allocations > 0);
    t_allocations = 0;
    t_count_allocations = true;
    for (int i = 0; i < 64; ++i) {
        idle.NoteCommand(static_cast<std::uint32_t>(i), 10, 20, 30);
        idle.NoteBarrier(2, 11, 40, 50);
        idle.NotePass(3, 100);
        idle.FinishFrame();
    }
    t_count_allocations = false;
    SX_CHECK(t_allocations == 0);
    SX_CHECK(!idle.active());
    SX_CHECK(idle.burst_count() == 0);
    SX_CHECK(idle.Snapshot().frame_count == 0);

    // Switch armed: four frames captured continuously into the ring, oldest
    // first, with commands, barriers and passes in order.
    GpuBurstFlightRecorder armed;
    std::vector<std::string> armed_blocks;
    armed.SetSink([&armed_blocks](const std::string& text) { armed_blocks.push_back(text); });
    armed.SetSwitchArmed(true);
    SX_CHECK(armed.active());
    for (std::uint64_t frame = 0; frame < 4; ++frame) {
        armed.NotePass(1, 1000 + frame);
        armed.NoteCommand(static_cast<std::uint32_t>(frame), 10 + frame, 1, 2);
        armed.NoteBarrier(3, 20 + frame, 4, 5);
        armed.FinishFrame();
    }
    SX_CHECK(armed.burst_count() == 0);
    capture::GpuBurstSnapshot armed_snapshot = armed.Snapshot();
    SX_CHECK(armed_snapshot.switch_armed);
    SX_CHECK(armed_snapshot.anomaly == 0);
    SX_CHECK(armed_snapshot.frame_count == 4);
    for (std::uint32_t frame = 0; frame < 4; ++frame) {
        const capture::GpuFlightFrame& recorded = armed_snapshot.frames[frame];
        SX_CHECK(recorded.frame == frame + 1);
        SX_CHECK(recorded.pass_count == 1);
        SX_CHECK(recorded.node_count == 3);
        SX_CHECK(recorded.anomaly == 0);
        SX_CHECK(recorded.nodes[0].kind == capture::GpuFlightOpKind::Pass);
        SX_CHECK(recorded.nodes[0].resource == 1000 + frame);
        SX_CHECK(recorded.nodes[0].pass == 0);
        SX_CHECK(recorded.nodes[1].kind == capture::GpuFlightOpKind::Command);
        SX_CHECK(recorded.nodes[1].code == frame);
        SX_CHECK(recorded.nodes[1].pass == 0);
        SX_CHECK(recorded.nodes[2].kind == capture::GpuFlightOpKind::Barrier);
        SX_CHECK(recorded.nodes[2].resource == 20 + frame);
    }
    // A fifth frame rotates the four-frame ring, oldest frame first.
    armed.NoteCommand(9, 99);
    armed.FinishFrame();
    armed_snapshot = armed.Snapshot();
    SX_CHECK(armed_snapshot.frame_count == 4);
    SX_CHECK(armed_snapshot.frames[0].frame == 2);
    SX_CHECK(armed_snapshot.frames[3].frame == 5);
    SX_CHECK(armed_snapshot.frames[3].node_count == 1);
    armed.SetSwitchArmed(false);
    SX_CHECK(!armed.active());

    // The node bound: one frame never grows past 128 nodes; the overflow is
    // counted instead of dropped silently.
    armed.SetSwitchArmed(true);
    for (int i = 0; i < 200; ++i) armed.NoteCommand(static_cast<std::uint32_t>(i), 1);
    armed.FinishFrame();
    armed_snapshot = armed.Snapshot();
    const capture::GpuFlightFrame& bounded = armed_snapshot.frames[3];
    SX_CHECK(bounded.node_count == capture::kGpuFlightBurstMaxNodes);
    SX_CHECK(bounded.dropped_nodes == 200 - capture::kGpuFlightBurstMaxNodes);
    armed.SetSwitchArmed(false);

    // Anomaly trigger with the switch off: the following four frames are
    // captured, the burst closes itself and the hot path goes idle again.
    GpuBurstFlightRecorder triggered;
    std::vector<std::string> burst_blocks;
    triggered.SetSink([&burst_blocks](const std::string& text) { burst_blocks.push_back(text); });
    triggered.NoteCommand(1, 1);
    triggered.FinishFrame();
    SX_CHECK(triggered.Snapshot().frame_count == 0);
    triggered.NoteAnomaly(capture::kGpuFlightAnomalyDeviceRemoved);
    SX_CHECK(triggered.active());
    for (std::uint64_t frame = 0; frame < 4; ++frame) {
        triggered.NotePass(1, 2000 + frame);
        triggered.NoteBarrier(1, 30 + frame);
        triggered.NoteCommand(static_cast<std::uint32_t>(frame), 40 + frame);
        triggered.FinishFrame();
    }
    SX_CHECK(!triggered.active());
    SX_CHECK(triggered.burst_count() == 1);
    SX_CHECK(burst_blocks.size() == 1);
    const capture::GpuBurstSnapshot burst = triggered.Snapshot();
    SX_CHECK(burst.frame_count == 4);
    SX_CHECK(burst.anomaly == capture::kGpuFlightAnomalyDeviceRemoved);
    SX_CHECK(!burst.switch_armed);
    for (std::uint32_t frame = 0; frame < 4; ++frame) {
        const capture::GpuFlightFrame& recorded = burst.frames[frame];
        SX_CHECK(recorded.anomaly == capture::kGpuFlightAnomalyDeviceRemoved);
        SX_CHECK(recorded.node_count == 3);
        SX_CHECK(recorded.pass_count == 1);
        SX_CHECK(recorded.nodes[0].kind == capture::GpuFlightOpKind::Pass);
        SX_CHECK(recorded.nodes[1].kind == capture::GpuFlightOpKind::Barrier);
        SX_CHECK(recorded.nodes[2].kind == capture::GpuFlightOpKind::Command);
    }
    SX_CHECK(burst_blocks[0].find("anomaly=1 ") != std::string::npos);
    SX_CHECK(burst_blocks[0].find("switch_armed=0 ") != std::string::npos);
    SX_CHECK(burst_blocks[0].find("frames=4") != std::string::npos);
    SX_CHECK(burst_blocks[0].find("burst_frame=3 ") != std::string::npos);
    SX_CHECK(burst_blocks[0].find("kind=pass ") != std::string::npos);
    SX_CHECK(burst_blocks[0].find("kind=barrier ") != std::string::npos);
    SX_CHECK(burst_blocks[0].find("kind=command ") != std::string::npos);
    SX_CHECK(armed_blocks.empty());
    // An idle note after the burst closes is dropped again.
    triggered.NoteCommand(7, 7);
    triggered.FinishFrame();
    const capture::GpuBurstSnapshot after = triggered.Snapshot();
    SX_CHECK(after.frame_count == 4);
    SX_CHECK(after.frames[0].frame == burst.frames[0].frame);
    SX_CHECK(triggered.burst_count() == 1);

    // Issue #1064: an anomaly burst with the switch armed is still delivered,
    // and the recorder stays live while the switch stays armed.
    {
        GpuBurstFlightRecorder armed_burst;
        std::vector<std::string> armed_burst_blocks;
        armed_burst.SetSink(
            [&armed_burst_blocks](const std::string& text) { armed_burst_blocks.push_back(text); });
        armed_burst.SetSwitchArmed(true);
        armed_burst.NoteAnomaly(capture::kGpuFlightAnomalyPresentRefused);
        for (std::uint64_t frame = 0; frame < 4; ++frame) {
            armed_burst.NotePass(1, 3000 + frame);
            armed_burst.NoteCommand(static_cast<std::uint32_t>(frame), 50 + frame);
            armed_burst.FinishFrame();
        }
        SX_CHECK(armed_burst.burst_count() == 1);
        SX_CHECK(armed_burst_blocks.size() == 1);
        SX_CHECK(armed_burst.active());
        SX_CHECK(armed_burst_blocks[0].find("switch_armed=1 ") != std::string::npos);
        SX_CHECK(armed_burst_blocks[0].find("anomaly=2 ") != std::string::npos);
        SX_CHECK(armed_burst_blocks[0].find("frames=4") != std::string::npos);
        armed_burst.SetSwitchArmed(false);
        SX_CHECK(!armed_burst.active());
    }

    // Issue #1064: concurrent writers on the armed recorder and a snapshot
    // reader running beside them. Every copied frame stays within the fixed
    // bounds and every node kind stays inside the enum; a torn copy fails.
    {
        GpuBurstFlightRecorder concurrent;
        concurrent.SetSwitchArmed(true);
        constexpr int kWriterThreads = 4;
        constexpr int kIterations = 600;
        std::atomic<bool> done{false};
        std::atomic<std::uint64_t> bad_snapshots{0};
        std::thread reader([&] {
            while (!done.load(std::memory_order_acquire)) {
                const capture::GpuBurstSnapshot snapshot = concurrent.Snapshot();
                if (snapshot.frame_count > capture::kGpuFlightBurstFrames) {
                    bad_snapshots.fetch_add(1, std::memory_order_relaxed);
                }
                for (std::uint32_t f = 0; f < snapshot.frame_count; ++f) {
                    const capture::GpuFlightFrame& frame = snapshot.frames[f];
                    if (frame.node_count > capture::kGpuFlightBurstMaxNodes ||
                        frame.pass_count > 1000000) {
                        bad_snapshots.fetch_add(1, std::memory_order_relaxed);
                    }
                    for (std::uint32_t n = 0; n < frame.node_count; ++n) {
                        const std::uint8_t kind = static_cast<std::uint8_t>(frame.nodes[n].kind);
                        if (kind > static_cast<std::uint8_t>(capture::GpuFlightOpKind::Pass)) {
                            bad_snapshots.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });
        std::vector<std::thread> threads;
        for (int t = 0; t < kWriterThreads; ++t) {
            threads.emplace_back([&concurrent, t] {
                for (int i = 0; i < kIterations; ++i) {
                    concurrent.NotePass(1, static_cast<std::uint64_t>(i));
                    concurrent.NoteCommand(static_cast<std::uint32_t>(t),
                                           static_cast<std::uint64_t>(i));
                    concurrent.NoteBarrier(2, static_cast<std::uint64_t>(i));
                    concurrent.FinishFrame();
                }
            });
        }
        for (std::thread& thread : threads) thread.join();
        done.store(true, std::memory_order_release);
        reader.join();
        SX_CHECK(bad_snapshots.load() == 0);
        const capture::GpuBurstSnapshot settled = concurrent.Snapshot();
        SX_CHECK(settled.switch_armed);
        SX_CHECK(settled.frame_count == capture::kGpuFlightBurstFrames);
        for (std::uint32_t f = 0; f < settled.frame_count; ++f) {
            const capture::GpuFlightFrame& frame = settled.frames[f];
            SX_CHECK(frame.node_count <= capture::kGpuFlightBurstMaxNodes);
        }
        concurrent.SetSwitchArmed(false);
        SX_CHECK(!concurrent.active());
    }
    return 0;
}

// Issue #1078: the dormant-until-armed NaN/Inf and flicker watchdog, and the
// structured device-removed crash-dump enrichment beside the DRED block.
int TestGpuWatchdog() {
    using capture::GpuWatchdog;
    using capture::GpuWatchdogConfig;
    using capture::GpuWatchdogFinding::kFlicker;
    using capture::GpuWatchdogFinding::kInf;
    using capture::GpuWatchdogFinding::kNaN;
    using capture::GpuWatchdogFinding::kNone;

    SX_CHECK(capture::GpuWatchdogSwitchOn("1"));
    SX_CHECK(!capture::GpuWatchdogSwitchOn("0"));
    SX_CHECK(!capture::GpuWatchdogSwitchOn("true"));
    SX_CHECK(!capture::GpuWatchdogSwitchOn(nullptr));
    SX_CHECK(std::string(capture::GpuWatchdogFindingName(kNone)) == "none");
    SX_CHECK(std::string(capture::GpuWatchdogFindingName(kNaN)) == "nan");
    SX_CHECK(std::string(capture::GpuWatchdogFindingName(kInf)) == "inf");
    SX_CHECK(std::string(capture::GpuWatchdogFindingName(kFlicker)) == "flicker");

    // Unarmed: the watchdog is dormant on NaN, Inf and flickering inputs.
    {
        GpuWatchdog dormant(GpuWatchdogConfig{}, false);
        std::vector<float> rt(64, 0.0f);
        rt[0] = std::numeric_limits<float>::quiet_NaN();
        SX_CHECK(dormant.ObserveRenderTarget(7, rt.data(), rt.size()) == kNone);
        rt[0] = std::numeric_limits<float>::infinity();
        SX_CHECK(dormant.ObserveRenderTarget(7, rt.data(), rt.size()) == kNone);
        std::vector<float> clean(64, 0.0f);
        SX_CHECK(dormant.ObserveRenderTarget(8, clean.data(), clean.size()) == kNone);
        std::fill(clean.begin(), clean.end(), 1.0f);
        SX_CHECK(dormant.ObserveRenderTarget(8, clean.data(), clean.size()) == kNone);
        const capture::GpuWatchdogStats stats = dormant.Stats();
        SX_CHECK(stats.observations == 0u);
        SX_CHECK(stats.nan_findings == 0u);
        SX_CHECK(stats.inf_findings == 0u);
        SX_CHECK(stats.flicker_findings == 0u);
        SX_CHECK(stats.watched_targets == 0u);
        SX_CHECK(stats.last_finding == kNone);
    }

    // Armed: NaN and Inf on a synthetic render target and compute output.
    {
        GpuWatchdog watchdog(GpuWatchdogConfig{}, true);
        watchdog.BeginFrame(5);
        std::vector<float> rt(64, 0.0f);
        SX_CHECK(watchdog.ObserveRenderTarget(7, rt.data(), rt.size()) == kNone);
        rt[3] = std::numeric_limits<float>::quiet_NaN();
        SX_CHECK(watchdog.ObserveRenderTarget(7, rt.data(), rt.size()) == kNaN);
        capture::GpuWatchdogStats stats = watchdog.Stats();
        SX_CHECK(stats.nan_values == 1u);
        SX_CHECK(stats.nan_findings == 1u);
        SX_CHECK(stats.last_finding == kNaN);
        SX_CHECK(stats.last_target == 7u);
        SX_CHECK(stats.last_frame == 5u);

        std::vector<float> compute(16, 1.0f);
        compute[2] = std::numeric_limits<float>::infinity();
        SX_CHECK(watchdog.ObserveComputeOutput(2, compute.data(), compute.size()) == kInf);
        stats = watchdog.Stats();
        SX_CHECK(stats.inf_values == 1u);
        SX_CHECK(stats.inf_findings == 1u);
        SX_CHECK(stats.last_finding == kInf);
        SX_CHECK(stats.last_target == 2u);
    }

    // Armed: a synthetic render target that toggles across frames trips the
    // flicker detector, while a static target does not.
    {
        GpuWatchdog watchdog(GpuWatchdogConfig{}, true);
        std::vector<float> frame(32, 0.0f);
        watchdog.BeginFrame(1);
        SX_CHECK(watchdog.ObserveRenderTarget(9, frame.data(), frame.size()) == kNone);
        watchdog.BeginFrame(2);
        SX_CHECK(watchdog.ObserveRenderTarget(9, frame.data(), frame.size()) == kNone);
        std::fill(frame.begin(), frame.end(), 1.0f);
        watchdog.BeginFrame(3);
        SX_CHECK(watchdog.ObserveRenderTarget(9, frame.data(), frame.size()) == kFlicker);
        const capture::GpuWatchdogStats stats = watchdog.Stats();
        SX_CHECK(stats.flicker_findings == 1u);
        SX_CHECK(stats.last_finding == kFlicker);
        SX_CHECK(stats.last_target == 9u);
        SX_CHECK(stats.last_frame == 3u);
        // A static target observed on consecutive frames is not flicker.
        GpuWatchdog static_watchdog(GpuWatchdogConfig{}, true);
        const std::vector<float> steady(32, 0.25f);
        SX_CHECK(static_watchdog.ObserveRenderTarget(4, steady.data(), steady.size()) == kNone);
        SX_CHECK(static_watchdog.ObserveRenderTarget(4, steady.data(), steady.size()) == kNone);
        SX_CHECK(static_watchdog.Stats().flicker_findings == 0u);
    }

    // Structured device-removed crash-dump enrichment beside the DRED block.
    {
        blackwall::gpu::DredForensics forensics;
        forensics.device_state = 6;
        forensics.page_fault_va = 0x1234;
        forensics.page_fault_allocations = true;
        blackwall::gpu::DredBreadcrumbNode node;
        node.command_list_name = "list";
        node.command_queue_name = "queue";
        node.command_history = {3, 6, 15};
        node.last_completed = 1;
        forensics.breadcrumbs.push_back(node);

        blackwall::gpu::DeviceRemovedCrashEnrichment enrichment;
        enrichment.device_removed = true;
        enrichment.hresult = 0x887A0005u;
        enrichment.watchdog_armed = true;
        enrichment.watchdog_finding = "flicker";
        enrichment.watchdog_target_id = 9;
        enrichment.watchdog_frame = 3;
        enrichment.watchdog_observations = 4;
        enrichment.watchdog_flicker_findings = 1;
        const std::string text =
            blackwall::gpu::FormatDeviceRemovedCrashDump(forensics, enrichment);
        SX_CHECK(text.find("device_removed=1") != std::string::npos);
        SX_CHECK(text.find("hresult=0x887A0005") != std::string::npos);
        SX_CHECK(text.find("watchdog_armed=1") != std::string::npos);
        SX_CHECK(text.find("watchdog_finding=flicker") != std::string::npos);
        SX_CHECK(text.find("watchdog_flicker_findings=1") != std::string::npos);
        SX_CHECK(text.find("dred_breadcrumbs=1") != std::string::npos);
        SX_CHECK(text.find("dred_stalled_node=0") != std::string::npos);
        SX_CHECK(text.find("dred_stalled_op=dispatch") != std::string::npos);
        SX_CHECK(text.find("DRED forensics") != std::string::npos);
        const blackwall::gpu::DeviceRemovedCrashEnrichment built =
            blackwall::gpu::BuildDeviceRemovedCrashEnrichment();
        SX_CHECK(!built.watchdog_finding.empty());
    }
    return 0;
}

}  // namespace

int main() {
    if (TestGpuFlightRecorder() != 0) return 1;
    if (TestGpuWatchdog() != 0) return 1;
#if defined(_WIN32)
    if (TestCaptureCaps() != 0) return 1;
    if (TestConcurrentCaptureCalls() != 0) return 1;
    if (TestLiveShimCapture() != 0) return 1;
    std::cout << "[test_live_frame_capture] caps, the live shim capture and the GPU flight "
                 "recorder passed\n";
#else
    std::cout << "[test_live_frame_capture] skipped: the shim capture needs Windows\n";
#endif
    return 0;
}
