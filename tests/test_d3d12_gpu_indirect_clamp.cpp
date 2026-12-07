// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage D3 of docs/AAA_READINESS.md: the clamping of indirect arguments
// that a compute shader wrote.
//
// The first part needs no device. A command signature's record is walked the way
// the signature names its own arguments, so the words that are counts are found
// where the title put them and nothing else is named: a draw bounds two of them,
// a dispatch and a mesh dispatch three, and a record that carries root constants
// ahead of an indexed draw is bounded at the words after the constants and not
// at the constants. The size arithmetic is checked against a count near the top
// of the range so it cannot wrap, and every shape a clamp would get wrong - a
// record that runs past its stride, a draw's record in a dispatch's signature, a
// signature that needs more clamped words than one pass serves - is refused
// rather than bounded in part.
//
// The second part is the clamping program itself: it is assembled as DXIL,
// wrapped in a DXBC container, and judged by the system `dxil.dll` before any
// device is asked to run it.
//
// The third part is live, on WARP and, with `BLACKWALL_PREFER_WARP=0`, on the
// discrete adapter, and it is what makes the stage discriminative. A compute
// shader writes an out-of-range group count into a DEFAULT-heap argument buffer
// and an out-of-range command count into a DEFAULT-heap count buffer - neither of
// which the CPU can map - and their bytes are read back first, so the record set
// is known to be out of range before the clamped call is made. `ExecuteIndirect`
// then runs it: the pass copies the record set, a dispatch bounds the counts, and
// the clamped copy is dispatched. The output proves the bounds are exact - the
// last group of the clamped 65535 wrote and the next one did not, and only the
// one record the clamped count allowed ran - and `ID3D12InfoQueue` is drained and
// asserted empty, so a barrier or a copy the layer refuses fails the run.
//
// A second live half drives the clamping pass directly for a record that carries
// more than one argument: four root constants ahead of an indexed draw. The
// constants come back exactly as they were written and only the two counts are
// bounded, which is the multi-argument rule stated in bytes.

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
#include "blackwall/gpu/shader_ir.h"
#include "sx_check.h"

#if defined(_WIN32)
#include "d3d12_indirect_gpu.h"
#endif

namespace gpu = blackwall::gpu;

namespace {

#define SX_CHECK(cond)                                                       \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_d3d12_gpu_indirect_clamp] FAILED: " #cond    \
                      << " at line " << __LINE__ << "\n";                    \
            return 1;                                                        \
        }                                                                    \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                            \
    do {                                                                             \
        const auto _a = (a);                                                         \
        const auto _b = (b);                                                         \
        if (!(_a == _b)) {                                                           \
            std::cerr << "[test_d3d12_gpu_indirect_clamp] FAILED: " #a " == " #b      \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__      \
                      << "\n";                                                       \
            return 1;                                                                \
        }                                                                            \
    } while (0)

using gpu::IndirectArgument;
using gpu::IndirectArgumentDesc;
using gpu::IndirectClampLimits;
using gpu::IndirectClampPlan;
using gpu::IndirectCountClampPlan;
using gpu::PlanIndirectClamp;
using gpu::PlanIndirectClampDispatches;
using gpu::PlanIndirectCountClamp;

// The sites a plan names, as (offset in dwords, limit) pairs, so a check reads
// like the record it is about.
bool HasSite(const IndirectClampPlan& plan, uint32_t offset_dwords, uint32_t limit) {
    for (uint32_t i = 0; i < plan.site_count; ++i) {
        if (plan.sites[i].offset_dwords == offset_dwords && plan.sites[i].limit == limit) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The plan of one clamping pass
// ---------------------------------------------------------------------------
int TestClampPlan() {
    // A draw's record is 16 bytes: the vertex count, the instance count, the
    // start vertex and the start instance. Only the first two are counts.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kDraw, 0u}};
        IndirectClampLimits limits{};
        limits.max_vertex_count = 4096u;
        limits.max_instance_count = 8u;
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(0u, 16u, 3u, descs, 1u, limits, plan).ok());
        SX_CHECK_EQ(plan.kind, 0u);
        SX_CHECK_EQ(plan.stride, 16u);
        SX_CHECK_EQ(plan.commands, 3u);
        SX_CHECK_EQ(plan.argument_bytes, 48ull);
        SX_CHECK_EQ(plan.site_count, 2u);
        SX_CHECK(HasSite(plan, 0u, 4096u));
        SX_CHECK(HasSite(plan, 1u, 8u));
    }

    // A dispatch's record is 12 bytes and all three of its words are group
    // counts, held to the host's own ceiling on one dimension.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kDispatch, 0u}};
        IndirectClampLimits limits{};
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(1u, 12u, 2u, descs, 1u, limits, plan).ok());
        SX_CHECK_EQ(plan.site_count, 3u);
        SX_CHECK(HasSite(plan, 0u, 65535u));
        SX_CHECK(HasSite(plan, 1u, 65535u));
        SX_CHECK(HasSite(plan, 2u, 65535u));
    }

    // A mesh dispatch is the same record with a different rule about which
    // signature it belongs to.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kDispatchMesh, 0u}};
        IndirectClampLimits limits{};
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(2u, 12u, 1u, descs, 1u, limits, plan).ok());
        SX_CHECK_EQ(plan.site_count, 3u);
        // The same record in a plain dispatch's signature is a disagreement
        // between the signature and what it runs, so it is refused.
        SX_CHECK(!PlanIndirectClamp(1u, 12u, 1u, descs, 1u, limits, plan).ok());
    }

    // A record that carries more than one argument: four root constants ahead
    // of an indexed draw. The counts sit after the constants and the constants
    // are not named at all, which is what keeps them exactly as written.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kConstant, 4u},
                                              {IndirectArgument::kDrawIndexed, 0u}};
        IndirectClampLimits limits{};
        limits.max_index_count = 1024u;
        limits.max_instance_count = 2u;
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(0u, 36u, 5u, descs, 2u, limits, plan).ok());
        SX_CHECK_EQ(plan.stride, 36u);
        SX_CHECK_EQ(plan.argument_bytes, 180ull);
        SX_CHECK_EQ(plan.site_count, 2u);
        // The constant words are dwords 0..3, the index count is dword 4 and the
        // instance count is dword 5.
        SX_CHECK(HasSite(plan, 4u, 1024u));
        SX_CHECK(HasSite(plan, 5u, 2u));
    }

    // A buffer view ahead of a draw names no count, so it moves the walk past
    // itself and nothing more.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kVertexBufferView, 0u},
                                              {IndirectArgument::kDraw, 0u}};
        IndirectClampLimits limits{};
        limits.max_vertex_count = 7u;
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(0u, 32u, 1u, descs, 2u, limits, plan).ok());
        SX_CHECK_EQ(plan.site_count, 1u);
        SX_CHECK(HasSite(plan, 4u, 7u));
    }

    // A bound of zero is no bound: the word belongs to the title's shader and
    // the plan does not name it.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kDrawIndexed, 0u}};
        IndirectClampLimits limits{};  // every bound zero
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(0u, 20u, 1u, descs, 1u, limits, plan).ok());
        SX_CHECK_EQ(plan.site_count, 0u);
    }

    // Every shape a clamp would get wrong is refused rather than bounded in
    // part.
    {
        const IndirectArgumentDesc draw[] = {{IndirectArgument::kDraw, 0u}};
        const IndirectArgumentDesc dispatch[] = {{IndirectArgument::kDispatch, 0u}};
        IndirectClampLimits limits{};
        limits.max_vertex_count = 16u;
        IndirectClampPlan plan{};
        // A stride of zero, or one that is not a whole number of dwords.
        SX_CHECK(!PlanIndirectClamp(0u, 0u, 1u, draw, 1u, limits, plan).ok());
        SX_CHECK(!PlanIndirectClamp(0u, 14u, 1u, draw, 1u, limits, plan).ok());
        // No record at all.
        SX_CHECK(!PlanIndirectClamp(0u, 16u, 0u, draw, 1u, limits, plan).ok());
        // No arguments, and a constant argument of no dwords.
        SX_CHECK(!PlanIndirectClamp(0u, 16u, 1u, nullptr, 1u, limits, plan).ok());
        SX_CHECK(!PlanIndirectClamp(0u, 16u, 1u, draw, 0u, limits, plan).ok());
        const IndirectArgumentDesc empty_constant[] = {{IndirectArgument::kConstant, 0u}};
        SX_CHECK(!PlanIndirectClamp(0u, 16u, 1u, empty_constant, 1u, limits, plan).ok());
        // A record whose arguments run past the stride its signature states: the
        // words after the stride belong to the next record.
        const IndirectArgumentDesc too_wide[] = {{IndirectArgument::kDrawIndexed, 0u}};
        SX_CHECK(!PlanIndirectClamp(0u, 16u, 1u, too_wide, 1u, limits, plan).ok());
        // A record that runs the other command: a dispatch in a draw's
        // signature, and a draw in a dispatch's.
        SX_CHECK(!PlanIndirectClamp(0u, 12u, 1u, dispatch, 1u, limits, plan).ok());
        SX_CHECK(!PlanIndirectClamp(1u, 16u, 1u, draw, 1u, limits, plan).ok());
        // A signature naming no command at all.
        const IndirectArgumentDesc views[] = {{IndirectArgument::kVertexBufferView, 0u}};
        SX_CHECK(!PlanIndirectClamp(0u, 16u, 1u, views, 1u, limits, plan).ok());
        // A kind the walk has no rule for.
        SX_CHECK(!PlanIndirectClamp(3u, 16u, 1u, draw, 1u, limits, plan).ok());
        // More clamped words than one pass serves: two commands in one record.
        const IndirectArgumentDesc two_draws[] = {{IndirectArgument::kDraw, 0u},
                                                 {IndirectArgument::kDraw, 0u}};
        limits.max_instance_count = 2u;
        SX_CHECK(PlanIndirectClamp(0u, 32u, 1u, two_draws, 2u, limits, plan).ok());
        SX_CHECK_EQ(plan.site_count, 4u);
        // Two indexed draws need four words, which one pass serves; three need
        // six, which it does not, so the record is refused rather than bounded
        // only in part.
        limits.max_index_count = 1u;
        const IndirectArgumentDesc two_indexed[] = {{IndirectArgument::kDrawIndexed, 0u},
                                                    {IndirectArgument::kDrawIndexed, 0u}};
        SX_CHECK(PlanIndirectClamp(0u, 40u, 1u, two_indexed, 2u, limits, plan).ok());
        SX_CHECK_EQ(plan.site_count, 4u);
        const IndirectArgumentDesc three_draws[] = {{IndirectArgument::kDraw, 0u},
                                                    {IndirectArgument::kDraw, 0u},
                                                    {IndirectArgument::kDraw, 0u}};
        SX_CHECK(!PlanIndirectClamp(0u, 48u, 1u, three_draws, 3u, limits, plan).ok());
    }

    // The bytes a record set occupies are taken in 64 bits, so a count near the
    // top of the range cannot wrap them into a smaller number than the buffer it
    // names.
    {
        const IndirectArgumentDesc descs[] = {{IndirectArgument::kDraw, 0u}};
        IndirectClampLimits limits{};
        limits.max_vertex_count = 16u;
        IndirectClampPlan plan{};
        SX_CHECK(PlanIndirectClamp(0u, 16u, 0xFFFFFFFFu, descs, 1u, limits, plan).ok());
        SX_CHECK_EQ(plan.argument_bytes, 16ull * 0xFFFFFFFFull);
    }

    // The count word's own bound, and the refusal of a call that may run no
    // command at all.
    {
        IndirectCountClampPlan count{};
        SX_CHECK(!PlanIndirectCountClamp(0u, count).ok());
        SX_CHECK(PlanIndirectCountClamp(7u, count).ok());
        SX_CHECK(count.clamps);
        SX_CHECK_EQ(count.limit, 7u);
    }

    // The dispatches one pass takes: one dispatch covers 65535 groups of 64
    // threads, and a set one record longer takes a second.
    {
        SX_CHECK_EQ(PlanIndirectClampDispatches(0u).dispatches, 0u);
        const auto one = PlanIndirectClampDispatches(1u);
        SX_CHECK_EQ(one.dispatches, 1u);
        SX_CHECK_EQ(one.thread_groups, 1u);
        SX_CHECK_EQ(one.records_per_dispatch, 64u);
        const auto exact = PlanIndirectClampDispatches(65535u * 64u);
        SX_CHECK_EQ(exact.dispatches, 1u);
        SX_CHECK_EQ(exact.thread_groups, 65535u);
        const auto split = PlanIndirectClampDispatches(65535u * 64u + 1u);
        SX_CHECK_EQ(split.dispatches, 2u);
        SX_CHECK_EQ(split.thread_groups, 65535u);
        SX_CHECK_EQ(split.records_per_dispatch, 65535u * 64u);
    }

    return 0;
}

// ---------------------------------------------------------------------------
// The clamping program's DXIL
// ---------------------------------------------------------------------------
// The program is the one the runner dispatches for a title's arguments. Judging
// it here is what makes the criterion "validated through dxil.dll" a fact about
// the shipped program and not about a neighbouring one.
int TestDxilStage() {
#if defined(_WIN32)
    std::vector<uint8_t> dxbc;
    std::string error;
    if (!blackwall::indirect::gpu::detail::BuildClampProgramDxbc(&dxbc, &error)) {
        std::cerr << "[test_d3d12_gpu_indirect_clamp] the clamping program did not build: "
                  << error << "\n";
        return 1;
    }
    SX_CHECK(!dxbc.empty());
    const blackwall::dxil::DxilValidationResult validation =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!validation.available) {
        // No dxil.dll on this host: the container is still a compute DXIL stage,
        // and test_shader_pipeline reports the same absence. Saying so here is
        // what keeps the claim exact.
        std::cout << "[test_d3d12_gpu_indirect_clamp] dxil.dll not found, the clamping "
                     "program is checked by inspection only: "
                  << validation.error << "\n";
        return 0;
    }
    if (!validation.passed) {
        std::cerr << "[test_d3d12_gpu_indirect_clamp] dxil.dll refused the clamping program: "
                  << validation.error << "\n";
        return 1;
    }
    std::cout << "[test_d3d12_gpu_indirect_clamp] dxil.dll validated the clamping program ("
              << dxbc.size() << " bytes)\n";
    return 0;
#else
    std::cout << "[test_d3d12_gpu_indirect_clamp] dxil.dll validation needs Windows\n";
    return 0;
#endif
}

}  // namespace

#if defined(_WIN32)
namespace {

namespace indirect_gpu = blackwall::indirect::gpu;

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
constexpr int kGuestDevCreateFence = 36;
constexpr int kGuestDevCreateCommandSignature = 41;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 16;
constexpr int kFenceSetEventOnCompletion = 9;
constexpr int kAllocReset = 8;
constexpr int kListClose = 9;
constexpr int kListReset = 10;
constexpr int kListDispatch = 14;
constexpr int kListSetPipelineState = 25;
constexpr int kListSetComputeRootSignature = 33;
constexpr int kListSetComputeRootSrv = 43;
constexpr int kListSetComputeRootUav = 45;
// The guest device this file opens is a `0x20004` SDK device, whose command list
// carries two methods the older layout does not, so every method from the old
// slot 59 on sits two slots further along. ExecuteIndirect is one of them.
constexpr int kListExecuteIndirect = 62;

// The group count the producer's shader writes, which no dispatch may ask for.
// The consumer runs one thread to a group, so a group count is directly readable
// off the output: group N writes dword N.
constexpr uint32_t kOutOfRangeGroups = 0xFFFFFFFFu;
// The output dwords the consumer could write at the most, so the first dword the
// clamp should have kept it from writing is inside the buffer.
constexpr uint32_t kOutputDwords = 65536u + 1u;
constexpr uint32_t kOutputBytes = kOutputDwords * 4u;

// The largest group count the host accepts in one dimension, which is the bound
// the pass holds a dispatch's groups to.
constexpr uint32_t kGroupLimit = 65535u;

struct Live {
    uint64_t handle = 0;
    void* guest_device = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    uint64_t fence_value = 0;
    void* producer_root_sig = nullptr;
    void* producer_pso = nullptr;
    void* consumer_root_sig = nullptr;
    void* consumer_pso = nullptr;
    void* signature = nullptr;
    bool released_everything = false;
};

// A buffer on a heap the CPU cannot map and a shader may write: exactly the case
// the clamping pass is there for.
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
    if (CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                  uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                  uintptr_t{D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
                  static_cast<void*>(nullptr), static_cast<void*>(nullptr), &resource) != 0) {
        return nullptr;
    }
    return resource;
}

// A root signature of `uav_count` root UAVs, which is all either program reads.
bool CreateUavRootSignature(Live& live, uint32_t uav_count, void** out) {
    D3D12_ROOT_PARAMETER params[2]{};
    for (uint32_t i = 0; i < uav_count; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[i].Descriptor.ShaderRegister = i;
        params[i].Descriptor.RegisterSpace = 0;
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = uav_count;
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
                                  static_cast<void*>(nullptr), out);
    as_blob->Release();
    if (err) static_cast<ID3DBlob*>(err)->Release();
    return hr == 0 && *out != nullptr;
}

// A compute program of one root UAV, compiled as SM 5.1 DXBC. Only the clamping
// pass is a DXIL program validated by dxil.dll; what these two do is write a
// record set and count what a dispatch wrote, which is not what is under test.
bool CreateUavPipeline(Live& live, void* root_sig, const std::string& source, void** out) {
    std::vector<uint8_t> dxbc;
    const blackwall::Status compiled = blackwall::CompileHlslToDxbc(source, "main", "cs_5_1", dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_d3d12_gpu_indirect_clamp] a program did not compile: "
                  << compiled.message << "\n";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_sig);
    desc.CS.pShaderBytecode = dxbc.data();
    desc.CS.BytecodeLength = dxbc.size();
    return CallGuest(live.guest_device, kGuestDevCreateComputePipelineState, &desc,
                     static_cast<void*>(nullptr), out) == 0 &&
           *out != nullptr;
}

// A command signature of one dispatch record: twelve bytes, three group counts.
bool CreateDispatchSignature(Live& live) {
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC desc{};
    desc.ByteStride = static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &arg;
    return CallGuest(live.guest_device, kGuestDevCreateCommandSignature, &desc,
                     static_cast<void*>(nullptr), static_cast<void*>(nullptr), &live.signature) ==
               0 &&
           live.signature != nullptr;
}

bool CreateLive(Live& live) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    // `BLACKWALL_PREFER_WARP=0` picks the discrete adapter instead, which is how
    // the same half runs on both.
    params.PreferWarp = 1;
    // The debug layer checks the transitions and the copies this stage depends
    // on. It is on here, and the run drains what it stored through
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

    // The producer writes the record set and the command count, so it binds two
    // root UAVs; the consumer writes only its output.
    SX_REQUIRE(CreateUavRootSignature(live, 2u, &live.producer_root_sig));
    SX_REQUIRE(CreateUavRootSignature(live, 1u, &live.consumer_root_sig));

    // The producer fills a record set and a command count the CPU can never see.
    // It writes two dispatch records: one the clamp leaves as it is, and one
    // whose group count no dispatch may ask for.
    const std::string producer = R"(
        RWByteAddressBuffer Args : register(u0);
        RWByteAddressBuffer Count : register(u1);
        [numthreads(1, 1, 1)]
        void main() {
            Args.Store3(0u, uint3(1u, 1u, 1u));
            Args.Store3(12u, uint3(0xFFFFFFFFu, 1u, 1u));
            Count.Store(0u, 1000u);
        }
    )";
    SX_REQUIRE(CreateUavPipeline(live, live.producer_root_sig, producer, &live.producer_pso));

    // The consumer writes one dword per group, so the number of dwords that were
    // written is the number of groups the dispatch was given.
    const std::string consumer = R"(
        RWByteAddressBuffer Out : register(u0);
        [numthreads(1, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            Out.Store(tid.x * 4u, 0x01010101u + tid.x);
        }
    )";
    SX_REQUIRE(CreateUavPipeline(live, live.consumer_root_sig, consumer, &live.consumer_pso));
    SX_REQUIRE(CreateDispatchSignature(live));
    return true;
}

bool SubmitAndWait(Live& live) {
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

bool ResetList(Live& live) {
    if (CallGuest(live.allocator, kAllocReset, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}) != 0) {
        return false;
    }
    return CallGuest(live.list, kListReset, live.allocator, static_cast<void*>(nullptr),
                     uintptr_t{0}) == 0;
}

// Zeroes a device-local buffer through the CPU's copy of it, so the dwords a
// clamped dispatch should not reach are known to hold nothing before it runs.
bool ZeroBuffer(Live& live, void* resource, uint32_t bytes) {
    void* mapped = nullptr;
    if (CallGuest(resource, kGuestResMap, uintptr_t{0}, static_cast<void*>(nullptr), &mapped) != 0 ||
        mapped == nullptr) {
        return false;
    }
    std::memset(mapped, 0, bytes);
    return CallGuest(resource, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr),
                     uintptr_t{0}) == 0;
}

// ---------------------------------------------------------------------------
// The debug layer's own verdict
// ---------------------------------------------------------------------------
struct DebugMessages {
    bool available = false;
    uint32_t corruptions = 0;
    uint32_t errors = 0;
};

DebugMessages CountDebugMessages(uint64_t device_handle, const char* who) {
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
            std::cerr << "[test_d3d12_gpu_indirect_clamp] " << who
                      << " debug corruption: " << text << "\n";
        } else if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++counts.errors;
            std::cerr << "[test_d3d12_gpu_indirect_clamp] " << who << " debug error: " << text
                      << "\n";
        }
    }
    info->ClearStoredMessages();
    info->Release();
    return counts;
}

void DestroyLive(Live& live) {
    if (live.fence) CallGuest(live.fence, kGuestRelease);
    if (live.signature) CallGuest(live.signature, kGuestRelease);
    if (live.consumer_pso) CallGuest(live.consumer_pso, kGuestRelease);
    if (live.consumer_root_sig) CallGuest(live.consumer_root_sig, kGuestRelease);
    if (live.producer_pso) CallGuest(live.producer_pso, kGuestRelease);
    if (live.producer_root_sig) CallGuest(live.producer_root_sig, kGuestRelease);
    if (live.list) CallGuest(live.list, kGuestRelease);
    if (live.allocator) CallGuest(live.allocator, kGuestRelease);
    if (live.queue) CallGuest(live.queue, kGuestRelease);
    if (live.guest_device) CallGuest(live.guest_device, kGuestRelease);
    if (live.handle) D3D12XboxDestroyDevice(live.handle);
}

// The native device behind a synthetic handle, referenced by the caller.
ID3D12Device* NativeDevice(uint64_t handle) {
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(handle, &native) != 0 || native == nullptr) return nullptr;
    return static_cast<ID3D12Device*>(native);
}

bool DeviceRemoved(uint64_t handle) {
    ID3D12Device* device = NativeDevice(handle);
    if (!device) return true;
    const HRESULT reason = device->GetDeviceRemovedReason();
    device->Release();
    return FAILED(reason);
}

// ---------------------------------------------------------------------------
// The live half: a record set a compute shader wrote, and the clamped call
// ---------------------------------------------------------------------------
// The CPU never writes the argument buffer or the count buffer. A compute program
// copies the record set out of an upload-heap buffer into a DEFAULT-heap one,
// where the host will not map it and nothing on this side can bound it, and the
// run reads both back first, so it knows the bytes really are out of range before
// the clamped call is made. That readback is the negative control: a producer
// that never ran, or one that wrote a small count, would be caught there and the
// clamped run below would prove nothing.
struct ClampCase {
    const char* name = "";
    uint32_t records = 0;     // how many dispatch records the producer writes
    uint32_t groups[4] = {};  // the group count of each of them
    bool from_count_buffer = false;
    uint32_t count_value = 0;  // what the GPU writes into the count buffer
    uint32_t max_count = 0;    // the most commands the call may run
    // The dwords of the output that should have been written: the group count the
    // records that ran asked for, after the clamp. Everything from here on must
    // be untouched.
    uint32_t written_dwords = 0;
    // A record set whose second record is poison: a group count no dispatch may
    // run. Set when the call's own count is the thing under test, so the run also
    // proves the poison record never ran.
    bool poison_second_record = false;
};

// The producer reads the record set out of a buffer the CPU can write and copies
// it into buffers only the GPU can reach. A fixed sixteen dwords is four records,
// and the command count sits at dword 64.
const char* kProducerSource = R"(
    ByteAddressBuffer Src : register(t0);
    RWByteAddressBuffer Args : register(u0);
    RWByteAddressBuffer Count : register(u1);
    [numthreads(1, 1, 1)]
    void main() {
        [unroll] for (uint i = 0; i < 16u; ++i) {
            Args.Store(i * 4u, Src.Load(i * 4u));
        }
        Count.Store(0u, Src.Load(64u * 4u));
    }
)";

// The producer's signature: the source as a root SRV, the record set and the
// count as root UAVs.
bool CreateProducerRootSignature(Live& live) {
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (uint32_t i = 0; i < 2u; ++i) {
        params[1u + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1u + i].Descriptor.ShaderRegister = i;
        params[1u + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 3;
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
                                  static_cast<void*>(nullptr), &live.producer_root_sig);
    as_blob->Release();
    if (err) static_cast<ID3DBlob*>(err)->Release();
    return hr == 0 && live.producer_root_sig != nullptr;
}

// Writes the record set and the command count into a buffer the CPU can reach,
// which the producer then copies into the two the CPU cannot.
void* CreateSourceBuffer(Live& live, const ClampCase& c) {
    constexpr uint32_t kSourceDwords = 65u;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kSourceDwords * 4u;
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
    auto* words = static_cast<uint32_t*>(mapped);
    std::memset(words, 0, kSourceDwords * 4u);
    for (uint32_t i = 0; i < c.records; ++i) {
        words[i * 3u + 0u] = c.groups[i];
        words[i * 3u + 1u] = 1u;
        words[i * 3u + 2u] = 1u;
    }
    words[64] = c.count_value;
    CallGuest(resource, kGuestResUnmap, uintptr_t{0}, static_cast<void*>(nullptr), uintptr_t{0});
    return resource;
}

int RunClampCase(const char* adapter, const ClampCase& c) {
    Live live;
    if (!CreateLive(live)) {
        std::cerr << "[test_d3d12_gpu_indirect_clamp] the " << adapter
                  << " device could not be created\n";
        return 1;
    }
    SX_REQUIRE(CreateProducerRootSignature(live));
    SX_REQUIRE(CreateUavPipeline(live, live.producer_root_sig, kProducerSource, &live.producer_pso));

    void* source = CreateSourceBuffer(live, c);
    SX_CHECK(source != nullptr);
    void* args = CreateDeviceLocalBuffer(live.guest_device, 4096u);
    void* counts = CreateDeviceLocalBuffer(live.guest_device, 4096u);
    void* output = CreateDeviceLocalBuffer(live.guest_device, kOutputBytes);
    SX_CHECK(args != nullptr);
    SX_CHECK(counts != nullptr);
    SX_CHECK(output != nullptr);
    const uint64_t source_va = static_cast<uint64_t>(
        CallGuest(source, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    const uint64_t args_va = static_cast<uint64_t>(
        CallGuest(args, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    const uint64_t counts_va = static_cast<uint64_t>(
        CallGuest(counts, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    const uint64_t output_va = static_cast<uint64_t>(
        CallGuest(output, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    SX_CHECK(source_va != 0);
    SX_CHECK(args_va != 0);
    SX_CHECK(counts_va != 0);
    SX_CHECK(output_va != 0);
    // The dwords the clamp should keep a dispatch away from hold nothing before
    // it runs, so writing them is something only an unclamped run could do.
    SX_CHECK(ZeroBuffer(live, output, kOutputBytes));

    D3D12XBOX_INDIRECT_CLAMP_STATS before{};
    SX_CHECK_EQ(D3D12XboxGetIndirectClampStats(&before), 0);

    // The producer's own submission: a compute program carries the record set and
    // the command count into the heaps the CPU cannot map.
    {
        SX_CHECK(CallGuest(live.list, kListSetComputeRootSignature, live.producer_root_sig,
                           uintptr_t{0}, uintptr_t{0}) == 0);
        SX_CHECK(CallGuest(live.list, kListSetPipelineState, live.producer_pso) == 0);
        SX_CHECK(CallGuest(live.list, kListSetComputeRootSrv, uintptr_t{0}, source_va,
                           uintptr_t{0}) == 0);
        SX_CHECK(CallGuest(live.list, kListSetComputeRootUav, uintptr_t{1}, args_va,
                           uintptr_t{0}) == 0);
        SX_CHECK(CallGuest(live.list, kListSetComputeRootUav, uintptr_t{2}, counts_va,
                           uintptr_t{0}) == 0);
        SX_CHECK(CallGuest(live.list, kListDispatch, uintptr_t{1}, uintptr_t{1}, uintptr_t{1}) == 0);
        SX_CHECK(CallGuest(live.list, kListClose) == 0);
        SX_CHECK(SubmitAndWait(live));
    }

    // The negative control, read out of the GPU's own buffers.
    {
        uint32_t record[12] = {};
        SX_CHECK_EQ(D3D12XboxReadBackShadow(args_va, 0, sizeof(record), record), 0);
        for (uint32_t i = 0; i < c.records; ++i) {
            SX_CHECK_EQ(record[i * 3u + 0u], c.groups[i]);
            SX_CHECK_EQ(record[i * 3u + 1u], 1u);
            SX_CHECK_EQ(record[i * 3u + 2u], 1u);
        }
        uint32_t count_word = 0;
        SX_CHECK_EQ(D3D12XboxReadBackShadow(counts_va, 0, sizeof(count_word), &count_word), 0);
        SX_CHECK_EQ(count_word, c.count_value);
        std::cout << "[test_d3d12_gpu_indirect_clamp] " << adapter << ", " << c.name
                  << ": the GPU wrote a record set the CPU cannot map, first group count "
                  << c.groups[0] << " and command count " << c.count_value << "\n";
    }

    // The clamped call.
    SX_CHECK(ResetList(live));
    SX_CHECK(CallGuest(live.list, kListSetComputeRootSignature, live.consumer_root_sig,
                       uintptr_t{0}, uintptr_t{0}) == 0);
    SX_CHECK(CallGuest(live.list, kListSetPipelineState, live.consumer_pso) == 0);
    SX_CHECK(CallGuest(live.list, kListSetComputeRootUav, uintptr_t{0}, output_va, uintptr_t{0}) ==
             0);
    SX_CHECK(CallGuest(live.list, kListExecuteIndirect,
                       reinterpret_cast<uintptr_t>(live.signature), uintptr_t{c.max_count},
                       reinterpret_cast<uintptr_t>(args), uintptr_t{0},
                       c.from_count_buffer ? reinterpret_cast<uintptr_t>(counts) : uintptr_t{0},
                       uintptr_t{0}) == 0);
    SX_CHECK(CallGuest(live.list, kListClose) == 0);
    SX_CHECK(SubmitAndWait(live));

    D3D12XBOX_INDIRECT_CLAMP_STATS after{};
    SX_CHECK_EQ(D3D12XboxGetIndirectClampStats(&after), 0);
    SX_CHECK_EQ(after.GpuFailures, before.GpuFailures);
    SX_CHECK_EQ(after.GpuClamped, before.GpuClamped + uint64_t{1});
    SX_CHECK(after.GpuDispatches >= before.GpuDispatches + uint64_t{1});
    if (c.from_count_buffer) {
        SX_CHECK_EQ(after.CountClamped, before.CountClamped + uint64_t{1});
    }

    // The bounds, exactly: everything the clamped run should have written holds
    // the value its own thread wrote, and the first dword past it holds nothing.
    for (uint32_t i = 0; i < c.written_dwords; i += 997u) {
        uint32_t value = 0;
        SX_CHECK_EQ(D3D12XboxReadBackShadow(output_va, i * 4u, sizeof(value), &value), 0);
        SX_CHECK_EQ(value, 0x01010101u + i);
    }
    uint32_t last = 0;
    SX_CHECK_EQ(D3D12XboxReadBackShadow(output_va, (c.written_dwords - 1u) * 4u, sizeof(last),
                                       &last),
                0);
    SX_CHECK_EQ(last, 0x01010101u + (c.written_dwords - 1u));
    uint32_t past = 0;
    SX_CHECK_EQ(D3D12XboxReadBackShadow(output_va, c.written_dwords * 4u, sizeof(past), &past), 0);
    SX_CHECK_EQ(past, 0u);
    if (c.poison_second_record) {
        // The record the call's count kept out of the run asks for 0xFFFFFFFF
        // groups. If it had run, the dword at the clamped group limit would hold
        // a value and, in all likelihood, the device would have been removed.
        uint32_t poison = 0;
        SX_CHECK_EQ(D3D12XboxReadBackShadow(output_va, (kGroupLimit - 1u) * 4u, sizeof(poison),
                                           &poison),
                    0);
        SX_CHECK_EQ(poison, 0u);
    }
    // ... and the same at the end of the buffer, where a run of the count the
    // producer wrote would have reached.
    uint32_t tail = 0;
    SX_CHECK_EQ(D3D12XboxReadBackShadow(output_va, (kOutputDwords - 1u) * 4u, sizeof(tail), &tail),
                0);
    SX_CHECK_EQ(tail, 0u);
    SX_CHECK(!DeviceRemoved(live.handle));

    std::cout << "[test_d3d12_gpu_indirect_clamp] " << adapter << ", " << c.name << ": "
              << (after.GpuDispatches - before.GpuDispatches) << " clamping dispatches, "
              << c.written_dwords << " dwords written and dword " << c.written_dwords
              << " untouched\n";

    const DebugMessages debug = CountDebugMessages(live.handle, adapter);
    if (!debug.available) {
        std::cout << "[test_d3d12_gpu_indirect_clamp] " << adapter
                  << ": no debug layer on this host, nothing drained from ID3D12InfoQueue\n";
    } else {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
        std::cout << "[test_d3d12_gpu_indirect_clamp] " << adapter
                  << ": the debug layer stored no corruption and no error\n";
    }

    CallGuest(output, kGuestRelease);
    CallGuest(counts, kGuestRelease);
    CallGuest(args, kGuestRelease);
    CallGuest(source, kGuestRelease);
    DestroyLive(live);
    return 0;
}

// A buffer of `bytes` on a heap of `heap_type`, in `state`.
ID3D12Resource* MakeBuffer(ID3D12Device* device, uint64_t bytes, D3D12_HEAP_TYPE heap_type,
                           D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heap_type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = heap_type == D3D12_HEAP_TYPE_DEFAULT
                     ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                     : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* out = nullptr;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                               IID_PPV_ARGS(&out)))) {
        return nullptr;
    }
    return out;
}

struct Raw {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;

    ~Raw() {
        if (fence) fence->Release();
        if (list) list->Release();
        if (allocator) allocator->Release();
        if (queue) queue->Release();
        if (device) device->Release();
    }

    bool Open(ID3D12Device* native) {
        device = native;
        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&allocator)))) {
            return false;
        }
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                             IID_PPV_ARGS(&list)))) {
            return false;
        }
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        return true;
    }

    bool Submit() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[1] = {list};
        queue->ExecuteCommandLists(1, lists);
        ++value;
        if (FAILED(queue->Signal(fence, value))) return false;
        if (FAILED(fence->SetEventOnCompletion(value, nullptr))) return false;
        return true;
    }

    bool Reset() {
        if (FAILED(allocator->Reset())) return false;
        return SUCCEEDED(list->Reset(allocator, nullptr));
    }
};

// Reads `bytes` of a GPU buffer back, through a readback buffer of the runner's
// own, so the words the clamping pass wrote can be checked one by one.
bool ReadBack(Raw& raw, ID3D12Resource* source, uint64_t bytes, std::vector<uint8_t>& out) {
    out.assign(static_cast<size_t>(bytes), 0u);
    ID3D12Resource* readback = MakeBuffer(raw.device, bytes, D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_STATE_COPY_DEST);
    if (!readback) return false;
    D3D12_RESOURCE_BARRIER to_source{};
    to_source.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_source.Transition.pResource = source;
    to_source.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_source.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    to_source.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    raw.list->ResourceBarrier(1, &to_source);
    raw.list->CopyBufferRegion(readback, 0, source, 0, bytes);
    D3D12_RESOURCE_BARRIER back{};
    back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    back.Transition.pResource = source;
    back.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    back.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    back.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    raw.list->ResourceBarrier(1, &back);
    const bool ok = raw.Submit();
    if (!ok) {
        readback->Release();
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    if (FAILED(readback->Map(0, &range, &mapped)) || !mapped) {
        readback->Release();
        return false;
    }
    std::memcpy(out.data(), mapped, static_cast<size_t>(bytes));
    readback->Unmap(0, nullptr);
    readback->Release();
    return true;
}

// Uploads `bytes` into a DEFAULT-heap buffer the caller owns, so the pass has a
// record set to clamp that the CPU never wrote in place.
bool Upload(Raw& raw, ID3D12Resource* destination, const void* data, uint64_t bytes) {
    ID3D12Resource* upload = MakeBuffer(raw.device, bytes, D3D12_HEAP_TYPE_UPLOAD,
                                        D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!upload) return false;
    void* mapped = nullptr;
    if (FAILED(upload->Map(0, nullptr, &mapped)) || !mapped) {
        upload->Release();
        return false;
    }
    std::memcpy(mapped, data, static_cast<size_t>(bytes));
    upload->Unmap(0, nullptr);
    raw.list->CopyBufferRegion(destination, 0, upload, 0, bytes);
    D3D12_RESOURCE_BARRIER to_indirect{};
    to_indirect.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_indirect.Transition.pResource = destination;
    to_indirect.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_indirect.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_indirect.Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    raw.list->ResourceBarrier(1, &to_indirect);
    const bool ok = raw.Submit();
    upload->Release();
    return ok;
}

// ---------------------------------------------------------------------------
// The live half: a record that carries more than one argument
// ---------------------------------------------------------------------------
// Four root constants ahead of an indexed draw. The clamping pass bounds the two
// counts and nothing else, which is the rule that keeps a multi-argument command
// signature's constant words exactly as the title's shader wrote them.
int RunMultiArgumentRecord(const char* adapter) {
    uint64_t handle = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    params.ProcessDebugFlags = 1;
    if (D3D12XboxCreateSyntheticDevice(&params, &handle) != 0) {
        std::cerr << "[test_d3d12_gpu_indirect_clamp] the " << adapter
                  << " device could not be created\n";
        return 1;
    }
    ID3D12Device* native = NativeDevice(handle);
    if (!native) {
        D3D12XboxDestroyDevice(handle);
        return 1;
    }
    Raw raw;
    if (!raw.Open(native)) {
        D3D12XboxDestroyDevice(handle);
        return 1;
    }

    // Two records of 36 bytes: four root constants, then an indexed draw's five
    // words. The constants are not counts and the run checks they survive.
    constexpr uint32_t kStride = 36u;
    constexpr uint32_t kRecords = 2u;
    constexpr uint32_t kArgBytes = kStride * kRecords;
    uint32_t records[kStride * kRecords / 4u] = {};
    const uint32_t constants0[4] = {0xAAAA0001u, 0xAAAA0002u, 0xAAAA0003u, 0xAAAA0004u};
    const uint32_t constants1[4] = {0xBBBB0001u, 0xBBBB0002u, 0xBBBB0003u, 0xBBBB0004u};
    std::memcpy(&records[0], constants0, sizeof(constants0));
    records[4] = 0xFFFFFFFFu;   // index count, past every bound
    records[5] = 5u;            // instance count, inside its bound
    records[6] = 0x1234u;       // start index, not a count
    records[7] = 0x55u;         // base vertex, not a count
    records[8] = 0x66u;         // start instance, not a count
    std::memcpy(&records[9], constants1, sizeof(constants1));
    records[13] = 7u;           // index count, inside its bound
    records[14] = 0xFFFFFFFFu;  // instance count, past its bound
    records[15] = 9u;
    records[16] = 10u;
    records[17] = 11u;

    ID3D12Resource* args =
        MakeBuffer(native, kArgBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    SX_CHECK(args != nullptr);
    SX_CHECK(Upload(raw, args, records, kArgBytes));
    SX_CHECK(raw.Reset());

    // The count buffer says 500 commands where the call may run two, which is the
    // count a title's own shader would leave behind.
    const uint32_t count_word = 500u;
    ID3D12Resource* counts =
        MakeBuffer(native, 256u, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    SX_CHECK(counts != nullptr);
    SX_CHECK(Upload(raw, counts, &count_word, sizeof(count_word)));
    SX_CHECK(raw.Reset());

    // The plan of the record, built from the signature's own arguments.
    const IndirectArgumentDesc descs[] = {{IndirectArgument::kConstant, 4u},
                                          {IndirectArgument::kDrawIndexed, 0u}};
    IndirectClampLimits limits{};
    limits.max_index_count = 1000u;
    limits.max_instance_count = 64u;
    IndirectClampPlan plan{};
    SX_CHECK(PlanIndirectClamp(0u, kStride, kRecords, descs, 2u, limits, plan).ok());
    SX_CHECK_EQ(plan.site_count, 2u);

    indirect_gpu::Clamper clamper(native);
    std::string error;
    if (!clamper.Prepare(&error)) {
        std::cerr << "[test_d3d12_gpu_indirect_clamp] the " << adapter
                  << " clamping pipelines did not build: " << error << "\n";
        args->Release();
        counts->Release();
        D3D12XboxDestroyDevice(handle);
        return 1;
    }
    SX_CHECK(clamper.validation_available());
    SX_CHECK(clamper.validation_passed());

    indirect_gpu::Scratch scratch;
    indirect_gpu::ClampRequest request;
    request.arguments = args;
    request.argument_offset = 0;
    request.argument_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    request.count = counts;
    request.count_offset = 0;
    request.count_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    request.count_limit = kRecords;
    indirect_gpu::PassStats stats{};
    ID3D12Resource* replaced = nullptr;
    SX_CHECK(clamper.Clamp(raw.list, request, plan, &scratch, &replaced, &stats, &error));
    SX_CHECK_EQ(replaced, static_cast<ID3D12Resource*>(nullptr));
    SX_CHECK(stats.executed);
    SX_CHECK(stats.count_clamped);
    SX_CHECK_EQ(stats.records, kRecords);
    SX_CHECK(stats.dispatches >= 2u);  // the record set, then the count
    SX_CHECK(scratch.resource != nullptr);
    SX_CHECK_EQ(scratch.state, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    SX_CHECK_EQ(scratch.size, static_cast<uint64_t>(kArgBytes) + 4ull);
    SX_CHECK(raw.Submit());
    SX_CHECK(raw.Reset());

    // The clamped copy, word by word.
    std::vector<uint8_t> clamped;
    SX_CHECK(ReadBack(raw, scratch.resource, scratch.size, clamped));
    const auto word = [&clamped](uint32_t index) -> uint32_t {
        uint32_t value = 0;
        std::memcpy(&value, clamped.data() + static_cast<size_t>(index) * 4u, 4u);
        return value;
    };
    // Record 0: the constants and the words that are not counts are untouched,
    // and both counts are inside their bounds.
    for (uint32_t i = 0; i < 4u; ++i) SX_CHECK_EQ(word(i), constants0[i]);
    SX_CHECK_EQ(word(4), 1000u);  // the index count, held to its bound
    SX_CHECK_EQ(word(5), 5u);     // already inside its bound, so left alone
    SX_CHECK_EQ(word(6), 0x1234u);
    SX_CHECK_EQ(word(7), 0x55u);
    SX_CHECK_EQ(word(8), 0x66u);
    // Record 1: the other way around.
    for (uint32_t i = 0; i < 4u; ++i) SX_CHECK_EQ(word(9u + i), constants1[i]);
    SX_CHECK_EQ(word(13), 7u);
    SX_CHECK_EQ(word(14), 64u);  // the instance count, held to its bound
    SX_CHECK_EQ(word(15), 9u);
    SX_CHECK_EQ(word(16), 10u);
    SX_CHECK_EQ(word(17), 11u);
    // The count word, held to the two records the call may run.
    SX_CHECK_EQ(word(18), kRecords);
    SX_CHECK(!DeviceRemoved(handle));

    std::cout << "[test_d3d12_gpu_indirect_clamp] " << adapter
              << ": a multi-argument record kept its 4 root constants and had only its "
                 "index and instance counts bounded, and the 500-command count became 2\n";

    const DebugMessages debug = CountDebugMessages(handle, adapter);
    if (debug.available) {
        SX_CHECK_EQ(debug.corruptions, uint32_t{0});
        SX_CHECK_EQ(debug.errors, uint32_t{0});
    }

    scratch.resource->Release();
    counts->Release();
    args->Release();
    D3D12XboxDestroyDevice(handle);
    return 0;
}

}  // namespace
#endif  // _WIN32

int main() {
    // Unbuffered, because the last line of a run that tears its device down is
    // still worth having in the log a failing ctest prints.
    std::cout << std::unitbuf;
    int result = TestClampPlan();
    if (result != 0) return result;
    result = TestDxilStage();
    if (result != 0) return result;
#if defined(_WIN32)
    const char* prefer = std::getenv("BLACKWALL_PREFER_WARP");
    const char* adapter =
        (prefer != nullptr && std::strcmp(prefer, "0") == 0) ? "the discrete adapter" : "WARP";
    result = RunMultiArgumentRecord(adapter);
    if (result != 0) return result;
    // Case one: a single record whose group count is past every limit the host
    // has, held to 65535 groups by the clamping pass.
    ClampCase groups;
    groups.name = "group count";
    groups.records = 1u;
    groups.groups[0] = kOutOfRangeGroups;
    groups.max_count = 1u;
    groups.written_dwords = kGroupLimit;
    result = RunClampCase(adapter, groups);
    if (result != 0) return result;
    // Case two: a command count the GPU wrote as 2 where the call may run 1. The
    // second record is poison - a group count no dispatch may run - so the run
    // also proves that record never ran. Only one record is executed, because a
    // host is free to run the record set's commands one at a time and this one is
    // about the count that decides how many of them there are.
    ClampCase count;
    count.name = "command count";
    count.records = 2u;
    count.groups[0] = 1u;
    count.groups[1] = kOutOfRangeGroups;
    count.from_count_buffer = true;
    count.count_value = 2u;
    count.max_count = 1u;
    count.written_dwords = 1u;
    count.poison_second_record = true;
    result = RunClampCase(adapter, count);
    if (result != 0) return result;
#else
    std::cout << "[test_d3d12_gpu_indirect_clamp] the live half needs D3D12 and Windows\n";
#endif
    std::cout << "[test_d3d12_gpu_indirect_clamp] all checks passed\n";
    return 0;
}
