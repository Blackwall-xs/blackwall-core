// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage D1 of docs/AAA_READINESS.md: the per-submission sync of a
// buffer's shadow, and the explicit GPU-to-CPU readback that follows it.
//
// The first part needs no device. The ranges one submission copies are planned
// from the pages the title wrote: a range that names no byte of the resource is
// dropped, one that runs past the end is clamped, two ranges close enough
// together are copied as one, and a plan that would record too many copies grows
// its gap instead of dropping a write the GPU never sees.
//
// The second part is live on a WARP device, through the guest COM path a title
// uses. A compute dispatch reads a buffer the CPU filled through its shadow and
// writes a buffer it never touched, with one submission in between: the bytes
// the CPU wrote reach the GPU before that dispatch runs, the CPU sees the bytes
// the shader wrote only after it has waited on the queue's fence and asked for
// them, a read of a nonzero range on a fresh buffer answers with the bytes the
// shader wrote at that offset, and a second submission of an untouched buffer
// records no copy at all. What the debug layer stored is drained and counted, so
// a transition or a copy the layer refuses fails the run.
//
// The dispatched program is SM 5.1 DXBC (compiled here with D3DCompile), so
// dxil.dll has nothing to check for it. The DXIL half of the criterion is the
// lifter's compute module, validated with dxil.dll in `TestDxilStage` below and,
// at length, in test_shader_pipeline.
//
// Issue #765 adds one live case beside them: with BLACKWALL_SHADOW_SLAB_ALLOCATOR
// on, several small shadow staging buffers are carved from bounded slabs, the
// explicit readback stages its pending writes through the streamed range pool,
// an oversized streamed request falls back per buffer and is counted, the sync
// and readback still see every dirty byte, and destroying the device releases
// every slab exactly once. The live cases before it run with the switch off and
// the slab counters are asserted untouched.
//
// Issue #581 adds one live case after it: the same synthetic compute frame
// runs twice, with BLACKWALL_DEFERRED_RELEASE_QUEUE off and on, and the output
// bytes are byte-identical; with the switch on the retired buffer proxies are
// queued and the last-device drain releases them with nothing left pending,
// and with it off the deferred counters do not move.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <d3d12.h>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_isa.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#include "blackwall/gpu/shader_ir.h"
#include "sx_check.h"

namespace {

#undef SX_CHECK
#undef SX_CHECK_EQ

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_d3d12_shadow_draw_sync] FAILED: " #cond          \
                      << " at line " << __LINE__ << "\n";                      \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                             \
    do {                                                                              \
        const auto _a = (a);                                                          \
        const auto _b = (b);                                                          \
        if (!(_a == _b)) {                                                            \
            std::cerr << "[test_d3d12_shadow_draw_sync] FAILED: " #a " == " #b        \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__      \
                      << "\n";                                                        \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

using blackwall::gpu::DirtyRange;
using blackwall::gpu::PlanShadowReadBack;
using blackwall::gpu::PlanShadowUpload;
using blackwall::gpu::ShadowUploadRange;

// True when `offset` lies inside one of the planned ranges.
bool Planned(const std::vector<ShadowUploadRange>& plan, uint64_t offset) {
    for (const ShadowUploadRange& range : plan) {
        if (offset >= range.offset && offset < range.offset + range.size) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The ranges one submission copies
// ---------------------------------------------------------------------------
int TestUploadPlan() {
    std::vector<DirtyRange> dirty;
    std::vector<ShadowUploadRange> plan;

    // A buffer the title did not write plans nothing, and is not an error.
    SX_CHECK(PlanShadowUpload(4096, dirty, 4096, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{0});

    // A resource with no size cannot be planned against.
    SX_CHECK(!PlanShadowUpload(0, dirty, 0, 0, plan).ok());

    // A range that starts at or past the end names no byte of the resource, so
    // it is dropped rather than handed to a copy the driver would refuse.
    dirty = {DirtyRange{4096, 4096}, DirtyRange{8192, 64}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 4096, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{0});

    // A range that runs past the end is clamped to it; a range left with no
    // bytes, or one that was empty already, is dropped.
    dirty = {DirtyRange{3800, 4096}, DirtyRange{1024, 0}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{1});
    SX_CHECK_EQ(plan[0].offset, 3800ull);
    SX_CHECK_EQ(plan[0].size, 296ull);

    // The plan comes back in order whatever order the pages were reported in,
    // and an overlapping pair is counted once.
    dirty = {DirtyRange{2048, 2048}, DirtyRange{0, 1024}, DirtyRange{512, 1024}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{2});
    SX_CHECK_EQ(plan[0].offset, 0ull);
    SX_CHECK_EQ(plan[0].size, 1536ull);  // 0..1024 and 512..1536, once
    SX_CHECK_EQ(plan[1].offset, 2048ull);
    SX_CHECK_EQ(plan[1].size, 2048ull);

    // Two ranges that touch are one copy; two a byte apart are one copy only
    // when the plan is allowed to cross the gap.
    dirty = {DirtyRange{0, 64}, DirtyRange{64, 64}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{1});
    SX_CHECK_EQ(plan[0].size, 128ull);
    dirty = {DirtyRange{0, 64}, DirtyRange{65, 64}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{2});
    SX_CHECK(PlanShadowUpload(4096, dirty, 1, 64, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{1});
    SX_CHECK_EQ(plan[0].size, 129ull);

    // A plan that would record more copies than the budget grows its gap rather
    // than drop a range: every byte the title wrote is still copied, which is
    // what makes the budget a limit on commands and not on writes.
    dirty = {DirtyRange{0, 1}, DirtyRange{100, 1}, DirtyRange{200, 1}, DirtyRange{300, 1}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 2, plan).ok());
    SX_CHECK(plan.size() <= size_t{2});
    SX_CHECK(Planned(plan, 0ull));
    SX_CHECK(Planned(plan, 100ull));
    SX_CHECK(Planned(plan, 200ull));
    SX_CHECK(Planned(plan, 300ull));
    // Without a budget the four stay four.
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 0, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{4});
    // The whole resource dirty is one copy, whatever the budget.
    dirty = {DirtyRange{0, 4096}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 1, plan).ok());
    SX_CHECK_EQ(plan.size(), size_t{1});
    SX_CHECK_EQ(plan[0].size, 4096ull);

    // Every planned range stays inside the resource.
    dirty = {DirtyRange{0, 1}, DirtyRange{100, 1}, DirtyRange{4000, 4096}};
    SX_CHECK(PlanShadowUpload(4096, dirty, 0, 1, plan).ok());
    for (const ShadowUploadRange& range : plan) {
        SX_CHECK(range.offset + range.size <= 4096ull);
    }
    return 0;
}

int TestReadBackPlan() {
    ShadowUploadRange range;

    // No size is the rest of the resource from the offset.
    SX_CHECK(PlanShadowReadBack(4096, 0, 0, range).ok());
    SX_CHECK_EQ(range.offset, 0ull);
    SX_CHECK_EQ(range.size, 4096ull);
    SX_CHECK(PlanShadowReadBack(4096, 4000, 0, range).ok());
    SX_CHECK_EQ(range.offset, 4000ull);
    SX_CHECK_EQ(range.size, 96ull);

    // A read that starts at the end reads no byte of the resource, which is
    // refused rather than answered with nothing.
    SX_CHECK(!PlanShadowReadBack(4096, 4096, 4, range).ok());
    SX_CHECK(!PlanShadowReadBack(4096, 8192, 0, range).ok());
    SX_CHECK(!PlanShadowReadBack(0, 0, 4, range).ok());

    // A read past the end is clamped to it, so a title cannot ask the CPU's
    // copy for the bytes of whatever follows it.
    SX_CHECK(PlanShadowReadBack(4096, 4000, 1024, range).ok());
    SX_CHECK_EQ(range.offset, 4000ull);
    SX_CHECK_EQ(range.size, 96ull);
    SX_CHECK(PlanShadowReadBack(4096, 0, 1ull << 32, range).ok());
    SX_CHECK_EQ(range.size, 4096ull);
    return 0;
}

// ---------------------------------------------------------------------------
// The DXIL half of the shader criterion
// ---------------------------------------------------------------------------
// The dispatched program below is DXBC, which the driver compiles itself, so
// dxil.dll never sees it. The lifter's compute module is DXIL, and dxil.dll
// checks every instruction name and opcode in it, so the stage this test is
// about (a compute thread that reads and writes a UAV) is validated here.
int TestDxilStage() {
    auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        }
    };
    blackwall::rdna2::NativeProgram prog{};
    prog.stage = blackwall::rdna2::HwStage::Cs;
    prog.threads = {8u, 1u, 1u};
    prog.vgprs = 16;
    prog.sgprs = 16;
    push_u32(prog.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 242u);  // v_mov_b32 v0, 1.0f
    push_u32(prog.code, (0x17Fu << 23) | (1u << 16));                    // s_endpgm

    std::vector<uint8_t> dxil;
    SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxil).ok());
    blackwall::ShaderModuleInfo info{};
    SX_CHECK(blackwall::InspectShaderContainer(dxil, info).ok());
    SX_CHECK_EQ(info.shader_model_major, 6);
    const blackwall::dxil::DxilValidationResult vr = blackwall::dxil::ValidateDxbcContainer(dxil);
    if (!vr.available) {
        // No dxil.dll on this host: the module is still a compute DXIL stage,
        // and test_shader_pipeline reports the same absence. Saying so here is
        // what keeps the claim exact.
        std::cout << "[test_d3d12_shadow_draw_sync] dxil.dll not found, compute DXIL stage "
                     "validated by inspection only: "
                  << vr.error << "\n";
        return 0;
    }
    if (!vr.passed) {
        std::cerr << "[test_d3d12_shadow_draw_sync] dxil.dll refused the compute stage: "
                  << vr.error << "\n";
        return 1;
    }
    std::cout << "[test_d3d12_shadow_draw_sync] dxil.dll validated the compute DXIL stage\n";
    return 0;
}

// ---------------------------------------------------------------------------
// The guest COM path a title drives
// ---------------------------------------------------------------------------
// One method of a guest proxy, called the way a title calls it.
template <typename... Args>
intptr_t CallGuest(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The console slots this file drives.
constexpr int kGuestRelease = 2;
constexpr int kGuestResMap = 8;
constexpr int kGuestResUnmap = 9;
constexpr int kGuestResGetGpuVa = 11;
constexpr int kGuestDevCreateCommandQueue = 8;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateComputePipelineState = 11;
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestDevCreateRootSignature = 16;
constexpr int kGuestDevCreateCommittedResource = 27;
constexpr int kGuestDevCreateHeap = 28;
constexpr int kGuestDevCreatePlacedResource = 29;
constexpr int kGuestDevCreateFence = 36;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 16;
constexpr int kFenceGetCompletedValue = 8;
constexpr int kFenceSetEventOnCompletion = 9;
constexpr int kAllocReset = 8;
constexpr int kListClose = 9;
constexpr int kListReset = 10;
constexpr int kListDispatch = 14;
constexpr int kListSetPipelineState = 25;
constexpr int kListSetComputeRootSignature = 33;
constexpr int kListSetComputeRootSrv = 43;
constexpr int kListSetComputeRootUav = 45;

// A compute thread that reads the value the CPU wrote and writes back three
// times it plus seven. The first page of the input is left alone on purpose, so
// the copy that carries the write has to be a range and not the whole buffer.
constexpr uint32_t kInputOffset = 4096;
constexpr uint32_t kThreads = 8;
constexpr uint32_t kBufferBytes = 8192;

struct Live {
    uint64_t handle = 0;
    void* guest_device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* root_sig = nullptr;
    void* pso = nullptr;
    void* input = nullptr;
    void* output = nullptr;
    void* fence = nullptr;
    uint64_t input_va = 0;
    uint64_t output_va = 0;
    uint64_t fence_value = 0;
};

// A buffer the GPU may write, on a heap the CPU cannot map: exactly the case
// the runner shadows.
void* CreateDeviceLocalBuffer(void* guest_device, uint32_t bytes) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* resource = nullptr;
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap, uintptr_t{D3D12_HEAP_FLAG_NONE},
                  &desc, uintptr_t{D3D12_RESOURCE_STATE_UNORDERED_ACCESS}, static_cast<void*>(nullptr),
                  static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    return resource;
}

// The root signature of the dispatch: the input as a root SRV and the output as
// a root UAV, so the run needs no descriptor heap and no staging descriptor.
bool CreateRootSignature(Live& live) {
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].Descriptor.RegisterSpace = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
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
    const std::string source = R"(
        ByteAddressBuffer In : register(t0);
        RWByteAddressBuffer Out : register(u0);
        [numthreads(8, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint value = In.Load(4096u + tid.x * 4u);
            Out.Store(tid.x * 4u, value * 3u + 7u);
        }
    )";
    std::vector<uint8_t> dxbc;
    const blackwall::Status compiled = blackwall::CompileHlslToDxbc(source, "main", "cs_5_1", dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_d3d12_shadow_draw_sync] the compute program did not compile: "
                  << compiled.message << "\n";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(live.root_sig);
    desc.CS.pShaderBytecode = dxbc.data();
    desc.CS.BytecodeLength = dxbc.size();
    return CallGuest(live.guest_device, kGuestDevCreateComputePipelineState, &desc,
                     static_cast<void*>(nullptr), &live.pso) == 0 &&
           live.pso != nullptr;
}

// Records the dispatch and submits it, so one submission carries the copies of
// everything the CPU wrote and then the commands that read them.
bool RecordAndSubmit(Live& live) {
    void* lists[1] = {live.list};
    if (CallGuest(live.queue, kQueueExecuteCommandLists, uintptr_t{1}, static_cast<void*>(lists),
                  uintptr_t{0}) != 0) {
        return false;
    }
    live.fence_value += 1;
    if (CallGuest(live.queue, kQueueSignal, live.fence, live.fence_value, uintptr_t{0}) != 0) {
        return false;
    }
    // A null event makes the wait return when the value is reached; a removed
    // device completes its fences instead of hanging here.
    return CallGuest(live.fence, kFenceSetEventOnCompletion, live.fence_value, uintptr_t{0},
                     uintptr_t{0}) == 0;
}

bool BeginDispatch(Live& live, bool reset) {
    if (reset) {
        // The allocator is reset before the list that used it, exactly as a
        // title does between frames.
        if (CallGuest(live.allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}) != 0) {
            return false;
        }
        if (CallGuest(live.list, kListReset, live.allocator, static_cast<void*>(nullptr),
                      uintptr_t{0}) != 0) {
            return false;
        }
    }
    if (CallGuest(live.list, kListSetComputeRootSignature, live.root_sig, uintptr_t{0},
                  uintptr_t{0}) != 0) {
        return false;
    }
    if (CallGuest(live.list, kListSetPipelineState, live.pso) != 0) {
        return false;
    }
    if (CallGuest(live.list, kListSetComputeRootSrv, uintptr_t{0}, live.input_va, uintptr_t{0}) !=
        0) {
        return false;
    }
    if (CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1}, live.output_va, uintptr_t{0}) !=
        0) {
        return false;
    }
    if (CallGuest(live.list, kListDispatch, uintptr_t{kThreads}, uintptr_t{1}, uintptr_t{1}) != 0) {
        return false;
    }
    return CallGuest(live.list, kListClose) == 0;
}

bool CreateLive(Live& live) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    // The debug layer checks the transitions and the copy bounds this stage
    // depends on. It is on here, and the live half drains what it stored through
    // ID3D12InfoQueue before it reports, so a mistake is a failed run and not a
    // warning scrolled past.
    params.ProcessDebugFlags = 1;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &live.handle) == 0);
    SX_REQUIRE(D3D12XboxCreateGuestDevice(live.handle, &live.guest_device) == 0);
    SX_REQUIRE(live.guest_device != nullptr);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateCommandQueue, &queue_desc,
                         static_cast<void*>(nullptr), &live.queue) == 0);
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateCommandAllocator,
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                         &live.allocator) == 0);
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, live.allocator,
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                         &live.list) == 0);
    SX_REQUIRE(CallGuest(live.guest_device, kGuestDevCreateFence, uintptr_t{0},
                         uintptr_t{D3D12_FENCE_FLAG_NONE}, static_cast<void*>(nullptr),
                         &live.fence) == 0);
    SX_REQUIRE(CreateRootSignature(live));
    SX_REQUIRE(CreatePipeline(live));

    live.input = CreateDeviceLocalBuffer(live.guest_device, kBufferBytes);
    live.output = CreateDeviceLocalBuffer(live.guest_device, kBufferBytes);
    SX_REQUIRE(live.input != nullptr);
    SX_REQUIRE(live.output != nullptr);
    live.input_va = static_cast<uint64_t>(CallGuest(live.input, kGuestResGetGpuVa, uintptr_t{0},
                                                    uintptr_t{0}, uintptr_t{0}));
    live.output_va = static_cast<uint64_t>(CallGuest(live.output, kGuestResGetGpuVa, uintptr_t{0},
                                                     uintptr_t{0}, uintptr_t{0}));
    SX_REQUIRE(live.input_va != 0);
    SX_REQUIRE(live.output_va != 0);
    return true;
}

void DestroyLive(Live& live) {
    if (live.fence) CallGuest(live.fence, kGuestRelease);
    if (live.pso) CallGuest(live.pso, kGuestRelease);
    if (live.root_sig) CallGuest(live.root_sig, kGuestRelease);
    if (live.list) CallGuest(live.list, kGuestRelease);
    if (live.allocator) CallGuest(live.allocator, kGuestRelease);
    if (live.queue) CallGuest(live.queue, kGuestRelease);
    if (live.input) CallGuest(live.input, kGuestRelease);
    if (live.output) CallGuest(live.output, kGuestRelease);
    if (live.guest_device) CallGuest(live.guest_device, kGuestRelease);
    if (live.handle) D3D12XboxDestroyDevice(live.handle);
}

// ---------------------------------------------------------------------------
// The debug layer's own verdict
// ---------------------------------------------------------------------------
// The live half creates its host device with the debug layer on. What that layer
// stores is not printed on its own - its messages go to the debug output - so a
// wrong barrier or a copy the layer refuses would be scrolled past. Draining
// ID3D12InfoQueue is what turns those into a failed run.
struct DebugMessages {
    // The host has a debug layer to ask. An image without the Graphics Tools
    // feature cannot enable one, and the run says so instead of passing quietly.
    bool available = false;
    uint32_t corruptions = 0;
    uint32_t errors = 0;
};

// Counts what the debug layer stored for this device, and prints each one so a
// failure names the violation. Corruption is the severity that says the run
// cannot be trusted, and an error is a violation this test does not raise on
// purpose, so both fail it.
DebugMessages CountDebugMessages(uint64_t device_handle) {
    DebugMessages counts;
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device_handle, &native) != 0 || native == nullptr) {
        return counts;
    }
    auto* device = static_cast<ID3D12Device*>(native);
    ID3D12InfoQueue* info = nullptr;
    const bool have_info = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info))) && info;
    device->Release();
    if (!have_info) {
        return counts;
    }
    counts.available = true;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T length = 0;
        if (FAILED(info->GetMessage(i, nullptr, &length)) || length == 0) continue;
        std::vector<char> bytes(length);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, message, &length))) continue;
        const char* text = message->pDescription ? message->pDescription : "";
        if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            ++counts.corruptions;
            std::cerr << "[test_d3d12_shadow_draw_sync] debug corruption: " << text << "\n";
        } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++counts.errors;
            std::cerr << "[test_d3d12_shadow_draw_sync] debug error: " << text << "\n";
        }
    }
    // The queue is per device and the run is over, so what was stored is not
    // asked for twice.
    info->ClearStoredMessages();
    info->Release();
    return counts;
}

// The live half: a dispatch over a buffer the CPU wrote through its shadow,
// with the CPU reading the shader's output back afterwards.
int TestLiveShadowSync() {
    Live live;
    SX_REQUIRE(CreateLive(live));

    D3D12XBOX_SHADOW_SYNC_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&before), 0);
    // Both buffers are on a heap the CPU cannot map and a shader may write, so
    // both hold a shadow: that is the rule this stage hooks.
    SX_CHECK_EQ(before.ShadowBuffers, uint64_t{2});
    SX_CHECK_EQ(before.ShadowBytes, uint64_t{2} * kBufferBytes);

    // The CPU writes four distinct values into the second page of the input,
    // through the copy the runner keeps for it, and one sentinel into the tail
    // of the output. The sentinel is a write the CPU may make before the
    // submission, and it is what makes a read clamped to the end of the buffer
    // checkable: the bytes there are known and are not the shader's.
    const uint32_t written[4] = {1u, 2u, 3u, 4u};
    const uint32_t kTailSentinel = 0xDEADBEEFu;
    void* mapped = nullptr;
    SX_CHECK_EQ(CallGuest(live.input, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &mapped),
                0);
    SX_CHECK(mapped != nullptr);
    std::memcpy(static_cast<uint8_t*>(mapped) + kInputOffset, written, sizeof(written));
    SX_CHECK_EQ(CallGuest(live.input, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);

    void* out_mapped = nullptr;
    SX_CHECK_EQ(CallGuest(live.output, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &out_mapped),
                0);
    SX_CHECK(out_mapped != nullptr);
    std::memcpy(static_cast<uint8_t*>(out_mapped) + (kBufferBytes - 4), &kTailSentinel,
                sizeof(kTailSentinel));
    SX_CHECK_EQ(CallGuest(live.output, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);

    // One submission: the pages the CPU wrote are copied to the resource before
    // the dispatch that reads them runs.
    SX_CHECK(BeginDispatch(live, /*reset=*/false));
    SX_CHECK(RecordAndSubmit(live));

    D3D12XBOX_SHADOW_SYNC_STATS after_first{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_first), 0);
    // Both buffers had something to copy: the page the CPU wrote in the input,
    // and the page the sentinel sits in. Two pages, not the whole 8 KiB each.
    SX_CHECK_EQ(after_first.Uploads, uint64_t{1});
    SX_CHECK_EQ(after_first.UploadBytes, uint64_t{8192});
    SX_CHECK_EQ(after_first.UploadRanges, uint64_t{2});

    // The CPU asks for what the shader wrote. The GPU's writes are not reported
    // by the host's page watch, so the answer comes from the readback copy that
    // this call makes and waits for.
    //
    // The first read of this buffer names a nonzero offset, on a fresh readback
    // buffer and into a poisoned destination: no earlier read at offset 0 can
    // leave the bytes that answer for it, so the answer has to come from the
    // copy this call records at the offset that was asked for.
    uint32_t partial[2] = {0xCDCDCDCDu, 0xCDCDCDCDu};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 8, sizeof(partial), partial), 0);
    SX_CHECK_EQ(partial[0], written[2] * 3u + 7u);  // 16, the third thread's output
    SX_CHECK_EQ(partial[1], written[3] * 3u + 7u);  // 19, the fourth thread's output

    // The bytes before the range that was read are untouched by that read: the
    // copy lands where it was asked for and nowhere else.
    uint32_t prefix[2] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, sizeof(prefix), prefix), 0);
    SX_CHECK_EQ(prefix[0], written[0] * 3u + 7u);
    SX_CHECK_EQ(prefix[1], written[1] * 3u + 7u);

    uint32_t readback[4] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, sizeof(readback), readback), 0);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t expected = written[i] * 3u + 7u;
        if (readback[i] != expected) {
            std::cerr << "[test_d3d12_shadow_draw_sync] thread " << i << " expected "
                      << expected << ", the CPU's copy holds " << readback[i] << "\n";
            return 1;
        }
    }
    D3D12XBOX_SHADOW_SYNC_STATS after_read{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_read), 0);
    // F10: one copy, not three. The first read finds the output buffer bound to a
    // shader, so the copy back runs and the bindings are spent; the two reads after
    // it find nothing a shader wrote since and are answered from the CPU's copy,
    // which the first one made equal to the GPU's.
    SX_CHECK_EQ(after_read.ReadBacks, uint64_t{1});
    SX_CHECK_EQ(after_read.ElidedWritebacks, uint64_t{2});
    SX_CHECK(after_read.ElidedBytes > uint64_t{0});
    SX_CHECK_EQ(after_read.WritebackBytes, uint64_t{kBufferBytes});
    SX_CHECK(after_read.ReadBackBytes >=
             uint64_t{sizeof(partial) + sizeof(prefix) + sizeof(readback)});

    // A read wider than what is left is clamped to the resource, and the bytes it
    // answers with are the ones the CPU put at the end: the copy and the read
    // agree at the last byte too, not only at offset 0.
    uint32_t tail[2] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, kBufferBytes - 4, 64, tail), 0);
    SX_CHECK_EQ(tail[0], kTailSentinel);
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, kBufferBytes, 4, tail), -1);
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, 0, nullptr), -1);
    SX_CHECK_EQ(D3D12XboxReadBackShadow(0x1000, 0, 4, tail), -1);

    // A second submission of buffers the CPU has not touched since copies
    // nothing: the watch reported the writes and nothing was written again.
    const uint64_t uploads_before = after_read.Uploads;
    SX_CHECK(BeginDispatch(live, /*reset=*/true));
    SX_CHECK(RecordAndSubmit(live));
    D3D12XBOX_SHADOW_SYNC_STATS after_second{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_second), 0);
    SX_CHECK_EQ(after_second.Uploads, uploads_before);
    SX_CHECK(after_second.SkippedBuffers >= after_read.SkippedBuffers + uint64_t{2});
    // The dispatch still wrote: the CPU sees the same values the second run
    // produced from the bytes the copy left behind.
    uint32_t again[4] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, sizeof(again), again), 0);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_CHECK_EQ(again[i], written[i] * 3u + 7u);
    }

    // A buffer on a heap the CPU can map is its own copy already, so it gets no
    // shadow and Map still answers with the host's own memory.
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 4096;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* visible = nullptr;
        SX_CHECK_EQ(CallGuest(live.guest_device, kGuestDevCreateCommittedResource, &heap,
                              uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                              uintptr_t{D3D12_RESOURCE_STATE_GENERIC_READ},
                              static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                              &visible),
                    0);
        SX_CHECK(visible != nullptr);
        D3D12XBOX_SHADOW_SYNC_STATS stats{};
        SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&stats), 0);
        SX_CHECK_EQ(stats.ShadowBuffers, uint64_t{2});
        void* visible_mapped = nullptr;
        SX_CHECK_EQ(CallGuest(visible, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                              &visible_mapped),
                    0);
        SX_CHECK(visible_mapped != nullptr);
        // The host resource's own memory, not a copy of it.
        static_cast<uint32_t*>(visible_mapped)[0] = 0xABCD1234u;
        SX_CHECK_EQ(static_cast<const uint32_t*>(visible_mapped)[0], 0xABCD1234u);
        CallGuest(visible, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                  uintptr_t{0});
        CallGuest(visible, kGuestRelease);
    }

    // F38: both shadowed buffers are in the 40-bit GPU address directory, so a
    // raw address in them names its page without a scan. The two buffers of this
    // run are 8 KiB each and 64 KiB-aligned, so the directory holds exactly the
    // pages they cover.
    {
        D3D12XBOX_HEAP_PLACEMENT_STATS placement{};
        SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&placement), 0);
        SX_CHECK(placement.GpuVaPages >= uint64_t{2});
        SX_CHECK(placement.GpuVaDirectories >= uint64_t{1});
        SX_CHECK(placement.GpuVaLookups > uint64_t{0});
    }

    // What the debug layer stored is the last word on the run: the transitions,
    // the copy bounds and the Map calls above are its to refuse, and a stored
    // corruption or error fails the test here instead of scrolling past.
    const DebugMessages debug = CountDebugMessages(live.handle);
    if (!debug.available) {
        std::cout << "[test_d3d12_shadow_draw_sync] no debug layer on this host, nothing "
                     "drained from ID3D12InfoQueue\n";
    } else {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
        std::cout << "[test_d3d12_shadow_draw_sync] the debug layer stored no corruption and no "
                     "error\n";
    }

    DestroyLive(live);
    return 0;
}

// ---------------------------------------------------------------------------
// F30: a mapped DEFAULT buffer no shader writes
// ---------------------------------------------------------------------------
// The D1 rule kept the CPU's copy for a buffer a shader may write, so a buffer
// with no UAV flag on a DEFAULT heap had no copy at all: Map asked the host for
// memory it does not have, which is an error the debug layer stores rather than
// an address. F30 makes the copy on the Map call, so the title's own writes
// reach the shader before the next submission.
int TestLiveNonUavDefaultBufferMap() {
    Live live;
    SX_REQUIRE(CreateLive(live));

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kBufferBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    void* input = nullptr;
    SX_CHECK_EQ(CallGuest(live.guest_device, kGuestDevCreateCommittedResource, &heap,
                          uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                          uintptr_t{D3D12_RESOURCE_STATE_COMMON}, static_cast<void*>(nullptr),
                          static_cast<void*>(nullptr), &input),
                0);
    SX_CHECK(input != nullptr);
    const uint64_t input_va = static_cast<uint64_t>(
        CallGuest(input, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    SX_CHECK(input_va != 0);

    // It holds no copy until the title maps it: nothing said the CPU would.
    D3D12XBOX_SHADOW_SYNC_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&before), 0);
    void* mapped = nullptr;
    SX_CHECK_EQ(CallGuest(input, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &mapped),
                0);
    SX_CHECK(mapped != nullptr);
    const uint32_t written[4] = {9u, 10u, 11u, 12u};
    std::memcpy(static_cast<uint8_t*>(mapped) + kInputOffset, written, sizeof(written));
    SX_CHECK_EQ(CallGuest(input, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);
    D3D12XBOX_SHADOW_SYNC_STATS after_map{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_map), 0);
    SX_CHECK_EQ(after_map.ShadowBuffers, before.ShadowBuffers + uint64_t{1});

    // One submission: the pages the CPU wrote are copied before the dispatch that
    // reads them, and the shader's output is read back on the CPU.
    live.input_va = input_va;
    SX_CHECK(BeginDispatch(live, /*reset=*/false));
    SX_CHECK(RecordAndSubmit(live));
    uint32_t readback[4] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, sizeof(readback), readback), 0);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_CHECK_EQ(readback[i], written[i] * 3u + 7u);
    }

    const DebugMessages debug = CountDebugMessages(live.handle);
    if (debug.available) {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
    }
    CallGuest(input, kGuestRelease);
    DestroyLive(live);
    return 0;
}

// ---------------------------------------------------------------------------
// F30: a real host heap and two placements that alias
// ---------------------------------------------------------------------------
// A title's CreateHeap makes a host ID3D12Heap, and a placed resource takes the
// offset the title named instead of an allocation of its own. Two placements at
// one offset share their bytes, so the second costs nothing - which is what the
// console's transient resources are built on.
int TestLivePlacedAliasing() {
    Live live;
    SX_REQUIRE(CreateLive(live));

    D3D12XBOX_HEAP_PLACEMENT_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&before), 0);

    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = 64 * 1024;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    void* heap = nullptr;
    SX_CHECK_EQ(CallGuest(live.guest_device, kGuestDevCreateHeap, &heap_desc,
                          static_cast<void*>(nullptr), &heap),
                0);
    SX_CHECK(heap != nullptr);

    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = kBufferBytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.Format = DXGI_FORMAT_UNKNOWN;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    auto create_placed = [&](void** out) {
        return CallGuest(live.guest_device, kGuestDevCreatePlacedResource, heap, uintptr_t{0},
                         &buffer_desc, uintptr_t{D3D12_RESOURCE_STATE_COMMON},
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr), out);
    };
    void* placed = nullptr;
    void* alias = nullptr;
    SX_CHECK_EQ(create_placed(&placed), 0);
    SX_CHECK(placed != nullptr);
    SX_CHECK_EQ(create_placed(&alias), 0);
    SX_CHECK(alias != nullptr);
    SX_CHECK(placed != alias);

    // The two placements are the same heap bytes, so the host gives them the
    // same GPU address: that is the console's aliasing, not two allocations.
    const uint64_t placed_va = static_cast<uint64_t>(
        CallGuest(placed, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    const uint64_t alias_va = static_cast<uint64_t>(
        CallGuest(alias, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    SX_CHECK(placed_va != 0);
    SX_CHECK_EQ(alias_va, placed_va);

    D3D12XBOX_HEAP_PLACEMENT_STATS after{};
    SX_CHECK_EQ(D3D12XboxGetHeapPlacementStats(&after), 0);
    SX_CHECK_EQ(after.Heaps, before.Heaps + uint64_t{1});
    SX_CHECK(after.HostHeaps >= before.HostHeaps + uint64_t{1});
    SX_CHECK(after.HostHeapBytes >= before.HostHeapBytes + uint64_t{64 * 1024});
    SX_CHECK(after.PlacedResources >= before.PlacedResources + uint64_t{2});
    SX_CHECK_EQ(after.CommittedFallbacks, before.CommittedFallbacks);
    SX_CHECK(after.AliasedPlacements >= before.AliasedPlacements + uint64_t{1});
    SX_CHECK(after.AliasedBytes >= before.AliasedBytes + uint64_t{kBufferBytes});
    SX_CHECK(after.XMemHeaps >= before.XMemHeaps + uint64_t{1});
    SX_CHECK(after.XMemBytes > before.XMemBytes);

    // The placed buffer is on a heap the CPU cannot map and no shader writes, so
    // its copy is made on the Map call; the dispatch then reads what the CPU
    // wrote at the offset it wrote it at.
    void* mapped = nullptr;
    SX_CHECK_EQ(CallGuest(placed, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &mapped),
                0);
    SX_CHECK(mapped != nullptr);
    const uint32_t written[4] = {13u, 14u, 15u, 16u};
    std::memcpy(static_cast<uint8_t*>(mapped) + kInputOffset, written, sizeof(written));
    SX_CHECK_EQ(CallGuest(placed, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);

    live.input_va = placed_va;
    SX_CHECK(BeginDispatch(live, /*reset=*/false));
    SX_CHECK(RecordAndSubmit(live));
    uint32_t readback[4] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, sizeof(readback), readback), 0);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_CHECK_EQ(readback[i], written[i] * 3u + 7u);
    }

    const DebugMessages debug = CountDebugMessages(live.handle);
    if (debug.available) {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
    }
    CallGuest(alias, kGuestRelease);
    CallGuest(placed, kGuestRelease);
    CallGuest(heap, kGuestRelease);
    DestroyLive(live);
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #765: small ShadowBuffers from the placed shadow slab allocator and the
// streamed range pool behind BLACKWALL_SHADOW_SLAB_ALLOCATOR
// ---------------------------------------------------------------------------

// Saves one environment variable and puts it back when this object leaves, so
// the switch cannot leak into another test in the process.
class ScopedEnvVar {
public:
    explicit ScopedEnvVar(const char* name) : name_(name) {
#if defined(_MSC_VER)
        char* current = nullptr;
        size_t current_bytes = 0;
        if (_dupenv_s(&current, &current_bytes, name_) == 0 && current != nullptr) {
            had_value_ = true;
            value_ = current;
        }
        std::free(current);
#else
        const char* current = std::getenv(name_);
        if (current != nullptr) {
            had_value_ = true;
            value_ = current;
        }
#endif
    }
    ~ScopedEnvVar() { Set(had_value_ ? value_.c_str() : nullptr); }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

    void Set(const char* value) {
#if defined(_WIN32)
        _putenv_s(name_, value ? value : "");
#else
        if (value) {
            setenv(name_, value, 1);
        } else {
            unsetenv(name_);
        }
#endif
    }

private:
    const char* name_;
    bool had_value_ = false;
    std::string value_;
};

// ---------------------------------------------------------------------------
// Issue #998: generation-tagged immutable range tracking and list-close
// transient constant fills
// ---------------------------------------------------------------------------
int TestImmutableRangeTracker() {
    using blackwall::gpu::DirtyRange;
    using blackwall::gpu::ImmutableRangeTracker;

    ScopedEnvVar env(blackwall::gpu::kImmutableRangeTrackingEnvVar);
    env.Set(nullptr);
    SX_CHECK(!blackwall::gpu::ImmutableRangeTrackingEnabled());
    env.Set("0");
    SX_CHECK(!blackwall::gpu::ImmutableRangeTrackingEnabled());
    env.Set("true");
    SX_CHECK(!blackwall::gpu::ImmutableRangeTrackingEnabled());
    env.Set("1");
    SX_CHECK(blackwall::gpu::ImmutableRangeTrackingEnabled());

    ImmutableRangeTracker tracker(4096);
    SX_CHECK_EQ(tracker.region_bytes(), uint64_t{4096});
    SX_CHECK_EQ(tracker.generation(), uint64_t{1});
    SX_CHECK(!tracker.IsImmutable(0, 4096));
    // Nothing is finalized yet, so the write watch still has to be queried.
    SX_CHECK(tracker.ShouldQueryWriteWatch(0, 4096));
    SX_CHECK_EQ(tracker.GetStats().skipped_queries, uint64_t{0});

    // Finalize one range at the current generation tag.
    uint64_t tag = 0;
    SX_CHECK(tracker.Finalize(1024, 1024, &tag).ok());
    SX_CHECK_EQ(tag, uint64_t{1});
    SX_CHECK(tracker.IsImmutable(1024, 1024));
    SX_CHECK(!tracker.IsImmutable(0, 4096));
    uint64_t range_tag = 0;
    SX_CHECK(tracker.RangeGeneration(1024, 1024, &range_tag));
    SX_CHECK_EQ(range_tag, uint64_t{1});
    // A finalized immutable range bypasses the write-watch query.
    SX_CHECK(!tracker.ShouldQueryWriteWatch(1024, 1024));
    SX_CHECK_EQ(tracker.GetStats().skipped_queries, uint64_t{1});
    SX_CHECK(tracker.ShouldQueryWriteWatch(0, 4096));

    // Touching finalizations merge into one immutable span.
    SX_CHECK(tracker.Finalize(0, 1024).ok());
    SX_CHECK(tracker.IsImmutable(0, 2048));
    SX_CHECK_EQ(tracker.Ranges().size(), size_t{1});
    SX_CHECK_EQ(tracker.Ranges()[0].offset, uint64_t{0});
    SX_CHECK_EQ(tracker.Ranges()[0].size, uint64_t{2048});

    // Filtering drops fully immutable dirty bytes and keeps only mutable pieces.
    std::vector<DirtyRange> dirty = {DirtyRange{0, 2048}, DirtyRange{2048, 512},
                                     DirtyRange{2560, 1024}};
    std::vector<DirtyRange> filtered;
    SX_CHECK(tracker.FilterDirtyRanges(dirty, filtered).ok());
    SX_CHECK_EQ(filtered.size(), size_t{2});
    SX_CHECK_EQ(filtered[0].offset, uint64_t{2048});
    SX_CHECK_EQ(filtered[0].size, uint64_t{512});
    SX_CHECK_EQ(filtered[1].offset, uint64_t{2560});
    SX_CHECK_EQ(filtered[1].size, uint64_t{1024});
    SX_CHECK_EQ(tracker.GetStats().filtered_ranges, uint64_t{1});
    SX_CHECK_EQ(tracker.GetStats().filtered_bytes, uint64_t{2048});

    // Invalidation splits the span, bumps the generation and resumes syncing.
    const uint64_t before_invalidation = tracker.generation();
    SX_CHECK(tracker.Invalidate(512, 512));
    SX_CHECK_EQ(tracker.generation(), before_invalidation + uint64_t{1});
    SX_CHECK(!tracker.IsImmutable(512, 512));
    SX_CHECK(tracker.IsImmutable(0, 512));
    SX_CHECK(tracker.IsImmutable(1024, 1024));
    SX_CHECK(tracker.ShouldQueryWriteWatch(512, 512));
    SX_CHECK(tracker.ShouldQueryWriteWatch(0, 4096));

    // Re-finalizing the invalidated range tags it with the new generation.
    SX_CHECK(tracker.Finalize(512, 512, &tag).ok());
    SX_CHECK_EQ(tag, before_invalidation + uint64_t{1});
    SX_CHECK(tracker.IsImmutable(0, 2048));

    // InvalidateAll drops every tracked span and bumps the generation again.
    const uint64_t before_all = tracker.generation();
    SX_CHECK(tracker.InvalidateAll());
    SX_CHECK_EQ(tracker.generation(), before_all + uint64_t{1});
    SX_CHECK(!tracker.IsImmutable(0, 4096));
    SX_CHECK(tracker.ShouldQueryWriteWatch(0, 4096));

    // Invalid requests are refused, and a past-the-end finalize is clipped.
    SX_CHECK(!tracker.Finalize(0, 0).ok());
    SX_CHECK(!tracker.Finalize(4096, 64).ok());
    SX_CHECK(tracker.Finalize(3500, 1024).ok());
    SX_CHECK(tracker.IsImmutable(3500, 596));
    return 0;
}

int TestListCloseTransientConstantFills() {
    using blackwall::gpu::ListCloseTransientConstantFills;
    using blackwall::gpu::StagedTransientConstantFill;

    ScopedEnvVar env(blackwall::gpu::kListCloseTransientConstEnvVar);
    env.Set(nullptr);
    SX_CHECK(!blackwall::gpu::ListCloseTransientConstEnabled());
    env.Set("0");
    SX_CHECK(!blackwall::gpu::ListCloseTransientConstEnabled());
    env.Set("true");
    SX_CHECK(!blackwall::gpu::ListCloseTransientConstEnabled());
    env.Set("1");
    SX_CHECK(blackwall::gpu::ListCloseTransientConstEnabled());

    ListCloseTransientConstantFills fills;
    uint32_t table_a[4] = {11u, 22u, 33u, 44u};
    uint32_t table_b[2] = {55u, 66u};
    SX_CHECK(fills.Enqueue(2, 0, 0x2000, table_a, sizeof(table_a)).ok());
    SX_CHECK(fills.Enqueue(3, 4, 0x3000, table_b, sizeof(table_b)).ok());
    SX_CHECK_EQ(fills.pending_count(), size_t{2});
    // Nothing is copied while the list is still recording.
    SX_CHECK_EQ(fills.staged_bytes(), uint64_t{0});
    SX_CHECK(fills.staged_data() == nullptr);

    // The transient pool may change before the list closes; the close copy sees
    // the bytes as they stand at close, not as they stood at record time.
    table_a[0] = 101u;
    table_a[1] = 102u;
    table_b[1] = 202u;
    std::vector<StagedTransientConstantFill> copies;
    SX_CHECK(fills.Commit(copies).ok());
    SX_CHECK_EQ(copies.size(), size_t{2});
    SX_CHECK_EQ(copies[0].slot, uint32_t{2});
    SX_CHECK_EQ(copies[0].dest_dword_offset, uint32_t{0});
    SX_CHECK_EQ(copies[0].destination, uint64_t{0x2000});
    SX_CHECK_EQ(copies[0].staging_offset, uint64_t{0});
    SX_CHECK_EQ(copies[0].bytes, uint64_t{16});
    SX_CHECK_EQ(copies[1].slot, uint32_t{3});
    SX_CHECK_EQ(copies[1].dest_dword_offset, uint32_t{4});
    SX_CHECK_EQ(copies[1].destination, uint64_t{0x3000});
    SX_CHECK_EQ(copies[1].staging_offset, uint64_t{16});
    SX_CHECK_EQ(copies[1].bytes, uint64_t{8});
    SX_CHECK_EQ(fills.pending_count(), size_t{0});
    SX_CHECK_EQ(fills.staged_bytes(), uint64_t{24});
    SX_CHECK(fills.staged_data() != nullptr);
    const auto* staged = static_cast<const uint8_t*>(fills.staged_data());
    uint32_t expected[6] = {101u, 102u, 33u, 44u, 55u, 202u};
    SX_CHECK(std::memcmp(staged, expected, sizeof(expected)) == 0);

    auto stats = fills.GetStats();
    SX_CHECK_EQ(stats.enqueued, uint64_t{2});
    SX_CHECK_EQ(stats.closes, uint64_t{1});
    SX_CHECK_EQ(stats.committed_fills, uint64_t{2});
    SX_CHECK_EQ(stats.committed_bytes, uint64_t{24});

    // A second close with nothing pending commits no new fill.
    SX_CHECK(fills.Commit(copies).ok());
    SX_CHECK(copies.empty());
    SX_CHECK_EQ(fills.staged_bytes(), uint64_t{0});
    stats = fills.GetStats();
    SX_CHECK_EQ(stats.closes, uint64_t{2});
    SX_CHECK_EQ(stats.committed_fills, uint64_t{2});

    // Invalid fills are refused and counted.
    SX_CHECK(!fills.Enqueue(0, 0, 0, nullptr, 8).ok());
    SX_CHECK(!fills.Enqueue(0, 0, 0, table_a, 0).ok());
    SX_CHECK_EQ(fills.GetStats().refused, uint64_t{2});

    // Reset drops pending and staged data while counters stay cumulative.
    SX_CHECK(fills.Enqueue(0, 0, 0x4000, table_a, sizeof(table_a)).ok());
    fills.Reset();
    SX_CHECK_EQ(fills.pending_count(), size_t{0});
    SX_CHECK_EQ(fills.staged_bytes(), uint64_t{0});
    SX_CHECK(fills.empty());
    return 0;
}

int TestIndirectCloseZeroing() {
    using blackwall::gpu::ApplyIndirectCloseZero;
    using blackwall::gpu::IndirectArgument;
    using blackwall::gpu::IndirectArgumentDesc;
    using blackwall::gpu::IndirectCloseZeroPlan;
    using blackwall::gpu::PlanIndirectCloseZero;

    // Issue #1077: the switch is off unless the value is exactly "1".
    ScopedEnvVar env(blackwall::gpu::kZeroIndirectAtCloseEnvVar);
    env.Set(nullptr);
    SX_CHECK(!blackwall::gpu::ZeroIndirectAtCloseEnabled());
    env.Set("0");
    SX_CHECK(!blackwall::gpu::ZeroIndirectAtCloseEnabled());
    env.Set("true");
    SX_CHECK(!blackwall::gpu::ZeroIndirectAtCloseEnabled());
    env.Set("1");
    SX_CHECK(blackwall::gpu::ZeroIndirectAtCloseEnabled());

    // A draw record: vertex count at dword 0, instance count at dword 1, and
    // the start locations at dwords 2 and 3 are never touched.
    const IndirectArgumentDesc draw_desc[1] = {{IndirectArgument::kDraw, 0}};
    IndirectCloseZeroPlan plan{};
    SX_CHECK(PlanIndirectCloseZero(0, 16, 4, 2, draw_desc, 1, plan).ok());
    SX_CHECK(plan.ok);
    SX_CHECK_EQ(plan.effective_count, uint32_t{2});
    SX_CHECK_EQ(plan.commands, uint32_t{4});
    SX_CHECK_EQ(plan.first_unused, uint32_t{2});
    SX_CHECK_EQ(plan.zeroed_records, uint32_t{2});
    SX_CHECK_EQ(plan.word_count, uint32_t{2});
    SX_CHECK_EQ(plan.word_offsets_dwords[0], uint32_t{0});
    SX_CHECK_EQ(plan.word_offsets_dwords[1], uint32_t{1});
    SX_CHECK_EQ(plan.zeroed_words, uint64_t{4});

    uint8_t records[4 * 16];
    std::memset(records, 0xAA, sizeof(records));
    SX_CHECK(ApplyIndirectCloseZero(plan, records, sizeof(records)).ok());
    for (size_t i = 0; i < 2 * 16; ++i) SX_CHECK_EQ(records[i], uint8_t{0xAA});
    for (uint32_t r = 2; r < 4; ++r) {
        const uint8_t* record = records + r * 16;
        for (size_t k = 0; k < 8; ++k) SX_CHECK_EQ(record[k], uint8_t{0});
        for (size_t k = 8; k < 16; ++k) SX_CHECK_EQ(record[k], uint8_t{0xAA});
    }

    // Every record used: an ok plan that zeroes nothing, and a no-op apply.
    SX_CHECK(PlanIndirectCloseZero(0, 16, 4, 4, draw_desc, 1, plan).ok());
    SX_CHECK_EQ(plan.zeroed_records, uint32_t{0});
    SX_CHECK_EQ(plan.zeroed_words, uint64_t{0});
    uint8_t untouched[4 * 16];
    std::memset(untouched, 0x55, sizeof(untouched));
    SX_CHECK(ApplyIndirectCloseZero(plan, untouched, sizeof(untouched)).ok());
    for (size_t i = 0; i < sizeof(untouched); ++i) SX_CHECK_EQ(untouched[i], uint8_t{0x55});

    // A count past the call's own maximum is bounded to it.
    SX_CHECK(PlanIndirectCloseZero(0, 16, 4, 9, draw_desc, 1, plan).ok());
    SX_CHECK_EQ(plan.effective_count, uint32_t{4});
    SX_CHECK_EQ(plan.zeroed_records, uint32_t{0});

    // A buffer that does not hold every record the plan names is refused and
    // left untouched.
    SX_CHECK(PlanIndirectCloseZero(0, 16, 4, 1, draw_desc, 1, plan).ok());
    SX_CHECK_EQ(plan.zeroed_records, uint32_t{3});
    uint8_t short_records[3 * 16];
    std::memset(short_records, 0x77, sizeof(short_records));
    SX_CHECK(!ApplyIndirectCloseZero(plan, short_records, sizeof(short_records)).ok());
    for (size_t i = 0; i < sizeof(short_records); ++i) SX_CHECK_EQ(short_records[i], uint8_t{0x77});

    // An indexed draw behind two dwords of root constants: the constants of
    // the unused record stay, only its count words at dwords 2 and 3 go.
    const IndirectArgumentDesc indexed_desc[2] = {{IndirectArgument::kConstant, 2},
                                                  {IndirectArgument::kDrawIndexed, 0}};
    SX_CHECK(PlanIndirectCloseZero(0, 8 + 20, 2, 1, indexed_desc, 2, plan).ok());
    SX_CHECK_EQ(plan.word_count, uint32_t{2});
    SX_CHECK_EQ(plan.word_offsets_dwords[0], uint32_t{2});
    SX_CHECK_EQ(plan.word_offsets_dwords[1], uint32_t{3});
    SX_CHECK_EQ(plan.zeroed_records, uint32_t{1});
    uint8_t indexed_records[2 * 28];
    std::memset(indexed_records, 0xAB, sizeof(indexed_records));
    SX_CHECK(ApplyIndirectCloseZero(plan, indexed_records, sizeof(indexed_records)).ok());
    for (size_t i = 0; i < 28; ++i) SX_CHECK_EQ(indexed_records[i], uint8_t{0xAB});
    const uint8_t* indexed_unused = indexed_records + 28;
    for (size_t k = 0; k < 8; ++k) SX_CHECK_EQ(indexed_unused[k], uint8_t{0xAB});
    for (size_t k = 8; k < 16; ++k) SX_CHECK_EQ(indexed_unused[k], uint8_t{0});
    for (size_t k = 16; k < 28; ++k) SX_CHECK_EQ(indexed_unused[k], uint8_t{0xAB});

    // A dispatch: the three group counts of the unused records are zeroed.
    const IndirectArgumentDesc dispatch_desc[1] = {{IndirectArgument::kDispatch, 0}};
    SX_CHECK(PlanIndirectCloseZero(1, 12, 3, 1, dispatch_desc, 1, plan).ok());
    SX_CHECK_EQ(plan.word_count, uint32_t{3});
    SX_CHECK_EQ(plan.zeroed_records, uint32_t{2});
    SX_CHECK_EQ(plan.zeroed_words, uint64_t{6});
    uint8_t dispatch_records[3 * 12];
    std::memset(dispatch_records, 0x3C, sizeof(dispatch_records));
    SX_CHECK(ApplyIndirectCloseZero(plan, dispatch_records, sizeof(dispatch_records)).ok());
    // The used record is left exactly as it was; the two unused records have
    // every group count zeroed.
    for (size_t i = 0; i < 12; ++i) SX_CHECK_EQ(dispatch_records[i], uint8_t{0x3C});
    for (size_t i = 12; i < 36; ++i) SX_CHECK_EQ(dispatch_records[i], uint8_t{0});

    // A mesh dispatch is a dispatch of kind 2 and nothing else.
    const IndirectArgumentDesc mesh_desc[1] = {{IndirectArgument::kDispatchMesh, 0}};
    SX_CHECK(PlanIndirectCloseZero(2, 12, 2, 1, mesh_desc, 1, plan).ok());
    SX_CHECK_EQ(plan.word_count, uint32_t{3});
    SX_CHECK(!PlanIndirectCloseZero(1, 12, 2, 1, mesh_desc, 1, plan).ok());
    SX_CHECK(!PlanIndirectCloseZero(0, 12, 2, 1, dispatch_desc, 1, plan).ok());
    SX_CHECK(!PlanIndirectCloseZero(1, 16, 2, 1, draw_desc, 1, plan).ok());

    // The malformed shapes are refused rather than zeroing the wrong words.
    SX_CHECK(!PlanIndirectCloseZero(3, 16, 2, 1, draw_desc, 1, plan).ok());
    SX_CHECK(!PlanIndirectCloseZero(0, 0, 2, 1, draw_desc, 1, plan).ok());
    SX_CHECK(!PlanIndirectCloseZero(0, 14, 2, 1, draw_desc, 1, plan).ok());
    SX_CHECK(!PlanIndirectCloseZero(0, 16, 0, 0, draw_desc, 1, plan).ok());
    SX_CHECK(!PlanIndirectCloseZero(0, 16, 2, 1, nullptr, 0, plan).ok());
    const IndirectArgumentDesc constants_only[1] = {{IndirectArgument::kConstant, 4}};
    SX_CHECK(!PlanIndirectCloseZero(0, 16, 2, 1, constants_only, 1, plan).ok());
    const IndirectArgumentDesc empty_constant[1] = {{IndirectArgument::kConstant, 0}};
    SX_CHECK(!PlanIndirectCloseZero(0, 16, 2, 1, empty_constant, 1, plan).ok());
    // A draw argument that runs past the stated stride is refused.
    SX_CHECK(!PlanIndirectCloseZero(0, 12, 2, 1, draw_desc, 1, plan).ok());
    // More count words than the site table holds is refused.
    const IndirectArgumentDesc three_draws[3] = {{IndirectArgument::kDraw, 0},
                                                 {IndirectArgument::kDraw, 0},
                                                 {IndirectArgument::kDraw, 0}};
    SX_CHECK(!PlanIndirectCloseZero(0, 48, 2, 1, three_draws, 3, plan).ok());

    // An unplanned pass writes nothing.
    IndirectCloseZeroPlan unplanned{};
    uint8_t guard[16];
    std::memset(guard, 0x11, sizeof(guard));
    SX_CHECK(!ApplyIndirectCloseZero(unplanned, guard, sizeof(guard)).ok());
    SX_CHECK_EQ(guard[0], uint8_t{0x11});
    return 0;
}

int TestBufaheadPrecopyQueue() {
    using blackwall::gpu::BufaheadPrecopyBudget;
    using blackwall::gpu::BufaheadPrecopyEntry;
    using blackwall::gpu::BufaheadPrecopyQueue;

    // Issue #1077: the switch is off unless the value is exactly "1".
    ScopedEnvVar env(blackwall::gpu::kBufaheadPrecopyEnvVar);
    env.Set(nullptr);
    SX_CHECK(!blackwall::gpu::BufaheadPrecopyEnabled());
    env.Set("0");
    SX_CHECK(!blackwall::gpu::BufaheadPrecopyEnabled());
    env.Set("yes");
    SX_CHECK(!blackwall::gpu::BufaheadPrecopyEnabled());
    env.Set("1");
    SX_CHECK(blackwall::gpu::BufaheadPrecopyEnabled());

    BufaheadPrecopyBudget budget;
    budget.items_per_frame = 2;
    budget.bytes_per_frame = 64;
    budget.max_queue_items = 3;
    budget.max_queue_bytes = 128;
    budget.max_item_bytes = 32;
    BufaheadPrecopyQueue queue(budget);
    SX_CHECK_EQ(queue.budget().max_queue_items, uint32_t{3});
    SX_CHECK_EQ(queue.pending_items(), size_t{0});
    SX_CHECK_EQ(queue.pending_bytes(), uint64_t{0});

    // An empty entry and one over the per-item cap are refused and counted.
    SX_CHECK(!queue.Enqueue(1, 0).ok());
    SX_CHECK(!queue.Enqueue(1, 33).ok());
    SX_CHECK_EQ(queue.GetStats().refused_invalid, uint64_t{2});
    SX_CHECK_EQ(queue.pending_items(), size_t{0});

    // Three entries fill the item cap; the fourth is refused and counted.
    SX_CHECK(queue.Enqueue(10, 16, 7).ok());
    SX_CHECK(queue.Enqueue(11, 16, 8).ok());
    SX_CHECK(queue.Enqueue(12, 16, 9).ok());
    SX_CHECK_EQ(queue.pending_items(), size_t{3});
    SX_CHECK_EQ(queue.pending_bytes(), uint64_t{48});
    SX_CHECK(!queue.Enqueue(13, 16, 10).ok());
    SX_CHECK_EQ(queue.GetStats().refused_full, uint64_t{1});
    SX_CHECK_EQ(queue.pending_items(), size_t{3});

    // One frame drains at most its item budget, oldest entry first.
    std::vector<BufaheadPrecopyEntry> drained;
    queue.BeginFrame();
    SX_CHECK_EQ(queue.DrainFrame(drained), size_t{2});
    SX_CHECK_EQ(drained.size(), size_t{2});
    SX_CHECK_EQ(drained[0].slot, uint32_t{10});
    SX_CHECK_EQ(drained[0].bytes, uint32_t{16});
    SX_CHECK_EQ(drained[0].generation, uint64_t{7});
    SX_CHECK_EQ(drained[1].slot, uint32_t{11});
    SX_CHECK_EQ(queue.pending_items(), size_t{1});
    SX_CHECK_EQ(queue.pending_bytes(), uint64_t{16});
    SX_CHECK_EQ(queue.frame_drained_items(), uint32_t{2});
    SX_CHECK_EQ(queue.frame_drained_bytes(), uint64_t{32});
    // The frame's item budget is spent: a second drain in the same frame
    // takes nothing more.
    SX_CHECK_EQ(queue.DrainFrame(drained), size_t{0});
    SX_CHECK(drained.empty());

    // A new frame refills the budget. The byte budget stops the drain after
    // the entries that fit, leaving the rest queued for the next frame.
    queue.BeginFrame();
    SX_CHECK(queue.Enqueue(13, 32, 11).ok());
    SX_CHECK(queue.Enqueue(14, 32, 12).ok());
    SX_CHECK_EQ(queue.pending_items(), size_t{3});
    SX_CHECK_EQ(queue.pending_bytes(), uint64_t{80});
    SX_CHECK_EQ(queue.DrainFrame(drained), size_t{2});
    SX_CHECK_EQ(drained[0].slot, uint32_t{12});
    SX_CHECK_EQ(queue.frame_drained_bytes(), uint64_t{48});
    SX_CHECK_EQ(queue.pending_items(), size_t{1});
    // The next entry needs 32 bytes and only 16 remain of the frame budget.
    SX_CHECK_EQ(queue.DrainFrame(drained), size_t{0});
    SX_CHECK_EQ(queue.pending_items(), size_t{1});

    // The idle drain never spends past the per-frame budget and never takes
    // more than the idle item count.
    queue.BeginFrame();
    SX_CHECK_EQ(queue.DrainIdle(drained, 0), size_t{0});
    SX_CHECK_EQ(queue.DrainIdle(drained, 1), size_t{1});
    SX_CHECK_EQ(drained[0].slot, uint32_t{14});
    SX_CHECK_EQ(queue.pending_items(), size_t{0});
    SX_CHECK_EQ(queue.DrainIdle(drained, 4), size_t{0});

    // A byte cap refuses an entry that would pass it even with room in the
    // item cap.
    BufaheadPrecopyBudget byte_budget = budget;
    byte_budget.max_queue_items = 100;
    byte_budget.max_queue_bytes = 40;
    BufaheadPrecopyQueue byte_queue(byte_budget);
    SX_CHECK(byte_queue.Enqueue(1, 32).ok());
    SX_CHECK(!byte_queue.Enqueue(2, 16).ok());
    SX_CHECK_EQ(byte_queue.GetStats().refused_full, uint64_t{1});
    SX_CHECK_EQ(byte_queue.pending_items(), size_t{1});
    SX_CHECK_EQ(byte_queue.pending_bytes(), uint64_t{32});

    // The counters are cumulative and the peaks never pass the caps.
    const auto stats = queue.GetStats();
    SX_CHECK_EQ(stats.enqueued, uint64_t{5});
    SX_CHECK_EQ(stats.enqueued_bytes, uint64_t{16 + 16 + 16 + 32 + 32});
    SX_CHECK_EQ(stats.drained, uint64_t{5});
    SX_CHECK_EQ(stats.drained_bytes, uint64_t{16 + 16 + 16 + 32 + 32});
    SX_CHECK_EQ(stats.frames, uint64_t{3});
    SX_CHECK(stats.peak_items <= uint64_t{3});
    SX_CHECK(stats.peak_bytes <= uint64_t{128});
    SX_CHECK_EQ(stats.peak_items, uint64_t{3});
    SX_CHECK_EQ(stats.peak_bytes, uint64_t{80});

    // Reset drops what is queued and the cumulative counters stay.
    SX_CHECK(queue.Enqueue(20, 8).ok());
    queue.Reset();
    SX_CHECK_EQ(queue.pending_items(), size_t{0});
    SX_CHECK_EQ(queue.pending_bytes(), uint64_t{0});
    SX_CHECK_EQ(queue.GetStats().enqueued, uint64_t{6});
    return 0;
}

int TestLiveShadowSlabWiring() {
    // Every live case before this one ran with the switch off: the slab lanes
    // were never armed and none of their counters moved.
    D3D12XBOX_SHADOW_SYNC_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&before), 0);
    SX_CHECK_EQ(before.ShadowSlabCarves, uint64_t{0});
    SX_CHECK_EQ(before.ShadowSlabFallbacks, uint64_t{0});
    SX_CHECK_EQ(before.ShadowSlabs, uint64_t{0});
    SX_CHECK_EQ(before.ShadowSlabCreates, uint64_t{0});
    SX_CHECK_EQ(before.ShadowSlabReleases, uint64_t{0});
    SX_CHECK_EQ(before.StreamedRangeCarves, uint64_t{0});
    SX_CHECK_EQ(before.StreamedRangeFallbacks, uint64_t{0});
    SX_CHECK_EQ(before.StreamedRangeSlabs, uint64_t{0});
    SX_CHECK_EQ(before.StreamedRangeSlabCreates, uint64_t{0});
    SX_CHECK_EQ(before.StreamedRangeSlabReleases, uint64_t{0});

    ScopedEnvVar env("BLACKWALL_SHADOW_SLAB_ALLOCATOR");
    env.Set("1");
    SX_CHECK(blackwall::gpu::ShadowSlabAllocatorEnabled());

    Live live;
    SX_REQUIRE(CreateLive(live));

    // Six more small GPU-owned buffers beside the live pair: eight small
    // shadowed buffers whose staging fits one 16 MiB slab.
    constexpr int kSmallCount = 6;
    std::vector<void*> small_buffers;
    std::vector<uint64_t> small_va;
    for (int i = 0; i < kSmallCount; ++i) {
        void* buffer = CreateDeviceLocalBuffer(live.guest_device, kBufferBytes);
        SX_CHECK(buffer != nullptr);
        small_buffers.push_back(buffer);
        small_va.push_back(static_cast<uint64_t>(
            CallGuest(buffer, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0})));
        SX_CHECK(small_va.back() != 0);
    }

    // The CPU writes a page into the input and a few words into each of the
    // six small buffers.
    const uint32_t written[4] = {1u, 2u, 3u, 4u};
    void* mapped = nullptr;
    SX_CHECK_EQ(CallGuest(live.input, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &mapped),
                0);
    SX_CHECK(mapped != nullptr);
    std::memcpy(static_cast<uint8_t*>(mapped) + kInputOffset, written, sizeof(written));
    SX_CHECK_EQ(CallGuest(live.input, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);
    for (int i = 0; i < kSmallCount; ++i) {
        void* small_mapped = nullptr;
        SX_CHECK_EQ(CallGuest(small_buffers[i], kGuestResMap, uintptr_t{0},
                              static_cast<void*>(nullptr), &small_mapped),
                    0);
        SX_CHECK(small_mapped != nullptr);
        const uint32_t pattern[4] = {0x100u + static_cast<uint32_t>(i), 0u, 0u,
                                     0x200u + static_cast<uint32_t>(i)};
        std::memcpy(small_mapped, pattern, sizeof(pattern));
        SX_CHECK_EQ(CallGuest(small_buffers[i], kGuestResUnmap, uintptr_t{0},
                              static_cast<void*>(nullptr), uintptr_t{0}),
                    0);
    }

    // One submission copies every dirty small shadow through its staging
    // buffer: the input and the six small buffers, seven carves from one slab
    // and no per-buffer fallback.
    SX_CHECK(BeginDispatch(live, /*reset=*/false));
    SX_CHECK(RecordAndSubmit(live));
    D3D12XBOX_SHADOW_SYNC_STATS after_submit{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_submit), 0);
    SX_CHECK_EQ(after_submit.ShadowSlabCarves - before.ShadowSlabCarves, uint64_t{7});
    SX_CHECK_EQ(after_submit.ShadowSlabFallbacks, uint64_t{0});
    SX_CHECK_EQ(after_submit.ShadowSlabs, uint64_t{1});
    SX_CHECK_EQ(after_submit.ShadowSlabCreates, uint64_t{1});
    SX_CHECK_EQ(after_submit.ShadowSlabBytes, uint64_t{16} * 1024 * 1024);
    SX_CHECK_EQ(after_submit.StreamedRangeCarves, uint64_t{0});
    SX_CHECK_EQ(after_submit.StreamedRangeFallbacks, uint64_t{0});

    // The dispatch still read the dirty bytes: the shader's output comes back
    // through the per-draw sync and the explicit readback unchanged.
    uint32_t readback[4] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, sizeof(readback), readback), 0);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_CHECK_EQ(readback[i], written[i] * 3u + 7u);
    }
    D3D12XBOX_SHADOW_SYNC_STATS after_output_read{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_output_read), 0);
    SX_CHECK_EQ(after_output_read.StreamedRangeCarves, uint64_t{0});

    // A CPU write into one of the small buffers after the submission, read
    // back through the explicit path: the pending bytes are staged in a range
    // carved from the streamed range pool (one 4 MiB slab), the readback sees
    // the new words, and no per-buffer fallback is counted.
    void* small_mapped = nullptr;
    SX_CHECK_EQ(CallGuest(small_buffers[0], kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &small_mapped),
                0);
    SX_CHECK(small_mapped != nullptr);
    const uint32_t patched[4] = {41u, 42u, 43u, 44u};
    std::memcpy(small_mapped, patched, sizeof(patched));
    SX_CHECK_EQ(CallGuest(small_buffers[0], kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);
    uint32_t patched_back[4] = {};
    SX_CHECK_EQ(D3D12XboxReadBackShadow(small_va[0], 0, sizeof(patched_back), patched_back), 0);
    for (uint32_t i = 0; i < 4; ++i) {
        SX_CHECK_EQ(patched_back[i], patched[i]);
    }
    D3D12XBOX_SHADOW_SYNC_STATS after_range_read{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_range_read), 0);
    SX_CHECK_EQ(after_range_read.StreamedRangeCarves - after_output_read.StreamedRangeCarves,
                uint64_t{1});
    SX_CHECK_EQ(after_range_read.StreamedRangeFallbacks, uint64_t{0});
    SX_CHECK_EQ(after_range_read.StreamedRangeSlabs, uint64_t{1});
    SX_CHECK_EQ(after_range_read.StreamedRangeSlabCreates, uint64_t{1});
    SX_CHECK_EQ(after_range_read.StreamedRangeSlabBytes, uint64_t{4} * 1024 * 1024);

    // A readback whose pending bytes exceed one 4 MiB slab: the streamed pool
    // refuses the request, the per-buffer fallback carries the bytes and is
    // counted, and the readback still answers with what the CPU wrote.
    constexpr uint32_t kLargeBytes = 6u * 1024u * 1024u;
    void* large = CreateDeviceLocalBuffer(live.guest_device, kLargeBytes);
    SX_CHECK(large != nullptr);
    const uint64_t large_va = static_cast<uint64_t>(
        CallGuest(large, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    SX_CHECK(large_va != 0);
    void* large_mapped = nullptr;
    SX_CHECK_EQ(CallGuest(large, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &large_mapped),
                0);
    SX_CHECK(large_mapped != nullptr);
    std::memset(large_mapped, 0x5A, 5u * 1024u * 1024u);
    const uint32_t anchor = 0x76543210u;
    std::memcpy(large_mapped, &anchor, sizeof(anchor));
    SX_CHECK_EQ(CallGuest(large, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);
    uint32_t large_back = 0;
    SX_CHECK_EQ(D3D12XboxReadBackShadow(large_va, 0, sizeof(large_back), &large_back), 0);
    SX_CHECK_EQ(large_back, anchor);
    D3D12XBOX_SHADOW_SYNC_STATS after_large_read{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_large_read), 0);
    SX_CHECK_EQ(after_large_read.StreamedRangeCarves, after_range_read.StreamedRangeCarves);
    SX_CHECK_EQ(after_large_read.StreamedRangeFallbacks - after_range_read.StreamedRangeFallbacks,
                uint64_t{1});

    // The debug layer's verdict on the staging copies, as in the other live
    // cases.
    const DebugMessages debug = CountDebugMessages(live.handle);
    if (debug.available) {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
    }

    // Teardown frees every slab once: the releases match the creates on both
    // lanes and no slab stays live.
    for (void* buffer : small_buffers) {
        CallGuest(buffer, kGuestRelease);
    }
    CallGuest(large, kGuestRelease);
    DestroyLive(live);
    D3D12XBOX_SHADOW_SYNC_STATS after_destroy{};
    SX_CHECK_EQ(D3D12XboxGetShadowSyncStats(&after_destroy), 0);
    SX_CHECK(after_destroy.ShadowSlabCreates >= uint64_t{1});
    SX_CHECK_EQ(after_destroy.ShadowSlabReleases, after_destroy.ShadowSlabCreates);
    SX_CHECK_EQ(after_destroy.ShadowSlabs, uint64_t{0});
    SX_CHECK_EQ(after_destroy.ShadowSlabBytes, uint64_t{0});
    SX_CHECK(after_destroy.StreamedRangeSlabCreates >= uint64_t{1});
    SX_CHECK_EQ(after_destroy.StreamedRangeSlabReleases,
                after_destroy.StreamedRangeSlabCreates);
    SX_CHECK_EQ(after_destroy.StreamedRangeSlabs, uint64_t{0});
    SX_CHECK_EQ(after_destroy.StreamedRangeSlabBytes, uint64_t{0});
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #581: resource retirement through the deferred release queue behind
// BLACKWALL_DEFERRED_RELEASE_QUEUE
// ---------------------------------------------------------------------------

// One synthetic compute frame on WARP through the guest COM path: the CPU
// writes four words into the input buffer's second page, one submission runs
// the dispatch that reads them, and the CPU reads the four outputs back. The
// buffers are released with the device the way a title tears its frame down.
int RunSyntheticDeferredFrame(std::vector<uint32_t>& values) {
    Live live;
    SX_REQUIRE(CreateLive(live));

    const uint32_t written[4] = {1u, 2u, 3u, 4u};
    void* mapped = nullptr;
    SX_CHECK_EQ(CallGuest(live.input, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr),
                          &mapped),
                0);
    SX_CHECK(mapped != nullptr);
    std::memcpy(static_cast<uint8_t*>(mapped) + kInputOffset, written, sizeof(written));
    SX_CHECK_EQ(CallGuest(live.input, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                          uintptr_t{0}),
                0);

    SX_CHECK(BeginDispatch(live, /*reset=*/false));
    SX_CHECK(RecordAndSubmit(live));

    values.assign(4, 0u);
    SX_CHECK_EQ(D3D12XboxReadBackShadow(live.output_va, 0, values.size() * sizeof(uint32_t),
                                       values.data()),
                0);

    const DebugMessages debug = CountDebugMessages(live.handle);
    if (debug.available) {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
    }

    // DestroyLive releases the two buffer proxies, then the queue, the guest
    // device and the device handle. With the switch on the two proxies are
    // retired instead of destroyed and the last device drains them.
    DestroyLive(live);
    return 0;
}

int TestLiveDeferredReleaseQueue() {
    ScopedEnvVar env("BLACKWALL_DEFERRED_RELEASE_QUEUE");

    // Switch off: the path is the one it always was, the proxies are destroyed
    // inline and no deferred counter moves.
    env.Set(nullptr);
    SX_CHECK(!blackwall::gpu::DeferredReleaseQueueEnabled());
    D3D12XBOX_DEFERRED_RELEASE_STATS before_off{};
    SX_CHECK_EQ(D3D12XboxGetDeferredReleaseStats(&before_off), 0);
    SX_CHECK_EQ(before_off.Pending, uint64_t{0});
    std::vector<uint32_t> off_values;
    SX_CHECK_EQ(RunSyntheticDeferredFrame(off_values), 0);
    D3D12XBOX_DEFERRED_RELEASE_STATS after_off{};
    SX_CHECK_EQ(D3D12XboxGetDeferredReleaseStats(&after_off), 0);
    SX_CHECK_EQ(after_off.Queued, before_off.Queued);
    SX_CHECK_EQ(after_off.Released, before_off.Released);
    SX_CHECK_EQ(after_off.PendingPeak, before_off.PendingPeak);
    SX_CHECK_EQ(after_off.Pending, uint64_t{0});
    SX_CHECK_EQ(off_values.size(), size_t{4});
    for (uint32_t i = 0; i < 4; ++i) {
        SX_CHECK_EQ(off_values[i], (i + 1u) * 3u + 7u);
    }

    // Switch on: the same frame produces byte-identical output, and the two
    // retired buffer proxies were queued and then released by the last-device
    // drain, in retirement order, with nothing left pending.
    env.Set("1");
    SX_CHECK(blackwall::gpu::DeferredReleaseQueueEnabled());
    std::vector<uint32_t> on_values;
    SX_CHECK_EQ(RunSyntheticDeferredFrame(on_values), 0);
    SX_CHECK_EQ(on_values.size(), off_values.size());
    SX_CHECK(std::memcmp(on_values.data(), off_values.data(),
                         off_values.size() * sizeof(uint32_t)) == 0);
    D3D12XBOX_DEFERRED_RELEASE_STATS after_on{};
    SX_CHECK_EQ(D3D12XboxGetDeferredReleaseStats(&after_on), 0);
    SX_CHECK(after_on.Queued - after_off.Queued >= uint64_t{2});
    SX_CHECK_EQ(after_on.Released - after_off.Released, after_on.Queued - after_off.Queued);
    SX_CHECK_EQ(after_on.Pending, uint64_t{0});
    SX_CHECK(after_on.PendingPeak - after_off.PendingPeak >= uint64_t{2});
    SX_CHECK(after_on.PendingPeak <= after_on.Queued);
    return 0;
}

}  // namespace

int main() {
    int result = TestUploadPlan();
    if (result != 0) return result;
    result = TestReadBackPlan();
    if (result != 0) return result;
    result = TestDxilStage();
    if (result != 0) return result;
    result = TestImmutableRangeTracker();
    if (result != 0) return result;
    result = TestListCloseTransientConstantFills();
    if (result != 0) return result;
    result = TestIndirectCloseZeroing();
    if (result != 0) return result;
    result = TestBufaheadPrecopyQueue();
    if (result != 0) return result;
#if defined(_WIN32)
    // The live cases below start with the shadow slab and deferred release
    // switches off, so the first three pin the unchanged per-buffer path before
    // Issue #765 arms the slab lane and Issue #581 arms the deferred release.
    _putenv_s("BLACKWALL_IMMUTABLE_RANGE_TRACKING", "");
    _putenv_s("BLACKWALL_LIST_CLOSE_TRANSIENT_CONST", "");
    _putenv_s("BLACKWALL_SHADOW_SLAB_ALLOCATOR", "");
    _putenv_s("BLACKWALL_DEFERRED_RELEASE_QUEUE", "");
    result = TestLiveShadowSync();
    if (result != 0) return result;
    result = TestLiveNonUavDefaultBufferMap();
    if (result != 0) return result;
    result = TestLivePlacedAliasing();
    if (result != 0) return result;
    result = TestLiveShadowSlabWiring();
    if (result != 0) return result;
    _putenv_s("BLACKWALL_SHADOW_SLAB_ALLOCATOR", "");
    result = TestLiveDeferredReleaseQueue();
    if (result != 0) return result;
#else
    std::cout << "[test_d3d12_shadow_draw_sync] the live half needs D3D12 and Windows\n";
#endif
    std::cout << "[test_d3d12_shadow_draw_sync] all checks passed\n";
    return 0;
}
