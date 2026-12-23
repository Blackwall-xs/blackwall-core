// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Covers stage C2 of docs/AAA_READINESS.md: live bindless descriptor tables and
// the remapping of a console root signature onto the host's.
//
// The first part needs no device. A console root signature is planned into the
// host's: every parameter is held to the host's own limits (the 64-DWORD
// root-signature budget, the root-constant ceiling, the sampler heap against
// the view heap, overlapping register windows) before any host signature is
// built from it.
//
// The second part is live: a real descriptor heap is written from a table of
// console descriptors, a compute pipeline reads it through a root signature
// that declares a bindless SRV table, and the values the shader writes back are
// checked against the table entries it was given. The table is re-staged and
// re-bound between dispatches, so the run also proves the table window and the
// re-resolution of a heap that moved are real and not reported.
//
// The shaders here are SM 5.1 DXBC (the translator compiles them with
// D3DCompile), so no dxil.dll validation applies to them; the DXIL half of the
// shader criterion is covered by test_shader_pipeline's validated SM 6.6
// module. The last part is live too: a guest command list publishes a bindless
// signature before its own draw and dispatch, which is the guest COM path.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif
#include <d3d12.h>
#if defined(_WIN32)
#include <dxcapi.h>
#endif

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/d3d12x_translate.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/shader_ir.h"
#include "skip_report.h"
#include "sx_check.h"

namespace {

#undef SX_CHECK
#undef SX_CHECK_EQ

constexpr const char* kTestName = "test_d3d12_bindless_root_sig";
constexpr unsigned kTrackedParts = 8;

// The plan and live table checks always run. The optional dxil.dll validation
// and the SM 6.6 compute state are recorded as skipped parts through the CTest
// skip contract and counted for the closing summary.
unsigned g_skipped_parts = 0;

#define SX_CHECK(cond)                                                         \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "[test_d3d12_bindless_root_sig] FAILED: " #cond        \
                      << " at line " << __LINE__ << "\n";                      \
            return 1;                                                          \
        }                                                                      \
    } while (0)

// A check with the values in it, so a failure says what it saw.
#define SX_CHECK_EQ(a, b)                                                        \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_d3d12_bindless_root_sig] FAILED: " #a " == " #b   \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__  \
                      << "\n";                                                   \
            return 1;                                                            \
        }                                                                        \
    } while (0)

// ---------------------------------------------------------------------------
// Building blocks shared by both halves
// ---------------------------------------------------------------------------

// A console descriptor of `bytes` carrying `kind` at `address` and `size`. The
// console puts the kind in the low two bits of the first word and the address
// and the size in the two 64-bit words that follow it.
void BuildConsoleDescriptor(uint8_t* raw, size_t bytes, uint32_t kind, uint64_t address,
                            uint64_t size) {
    std::memset(raw, 0, bytes);
    const uint32_t w0 = kind & 0x3u;
    std::memcpy(raw + 0, &w0, 4);
    std::memcpy(raw + 8, &address, 8);
    std::memcpy(raw + 16, &size, 8);
}

// A table of `entries` console descriptors, each `slot_bytes` long, the i-th
// naming `base_va + i * stride` for `size` bytes.
std::vector<uint8_t> BuildConsoleTable(uint32_t entries, uint32_t slot_bytes, uint32_t kind,
                                       uint64_t base_va, uint64_t stride, uint64_t size) {
    std::vector<uint8_t> raw(static_cast<size_t>(entries) * slot_bytes, 0);
    for (uint32_t i = 0; i < entries; ++i) {
        BuildConsoleDescriptor(raw.data() + static_cast<size_t>(i) * slot_bytes, slot_bytes, kind,
                               base_va + static_cast<uint64_t>(i) * stride, size);
    }
    return raw;
}

D3D12XBOX_ROOT_PARAMETER_DESC ConstantsParam(uint32_t shader_register, uint32_t dwords) {
    D3D12XBOX_ROOT_PARAMETER_DESC p{};
    p.Kind = D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS;
    p.ShaderRegister = shader_register;
    p.Num32BitValues = dwords;
    return p;
}

D3D12XBOX_ROOT_PARAMETER_DESC TableParam(uint32_t shader_register,
                                         uint32_t range_type,
                                         uint32_t heap_type,
                                         uint32_t base_descriptor,
                                         uint32_t num_descriptors) {
    D3D12XBOX_ROOT_PARAMETER_DESC p{};
    p.Kind = D3D12XBOX_ROOT_PARAMETER_KIND_TABLE;
    p.ShaderRegister = shader_register;
    p.RangeType = range_type;
    p.HeapType = heap_type;
    p.BaseDescriptor = base_descriptor;
    p.NumDescriptors = num_descriptors;
    return p;
}

D3D12XBOX_ROOT_PARAMETER_DESC RootDescriptorParam(uint32_t kind, uint32_t shader_register) {
    D3D12XBOX_ROOT_PARAMETER_DESC p{};
    p.Kind = kind;
    p.ShaderRegister = shader_register;
    p.NumDescriptors = 0;
    return p;
}

// Plans a signature of `params` and returns the plan's result code.
int32_t Plan(std::vector<D3D12XBOX_ROOT_PARAMETER_DESC>& params,
             D3D12XBOX_ROOT_SIGNATURE_PLAN& plan,
             std::vector<D3D12XBOX_ROOT_PARAMETER_REMAP>* remaps,
             uint32_t* bad) {
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = static_cast<uint32_t>(params.size());
    desc.Parameters = params.empty() ? nullptr : params.data();
    if (remaps) {
        remaps->assign(params.size(), D3D12XBOX_ROOT_PARAMETER_REMAP{});
    }
    const uint32_t capacity = remaps ? static_cast<uint32_t>(remaps->size()) : 0u;
    return D3D12XboxPlanBindlessRootSignature(
        &desc, remaps ? remaps->data() : nullptr, capacity, &plan, bad);
}

// ---------------------------------------------------------------------------
// The plan: the console's slot order is the host's, and the cost is the host's
// ---------------------------------------------------------------------------
int TestPlanKeepsConsoleOrder() {
    std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> params = {
        ConstantsParam(0u, 4u),                                                  // b0, 4 DWORDs
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 8u),          // t0..t7
        RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_UAV, 0u),              // u0
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2u, 2u),              // s0..s1
        RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_CBV, 2u),             // b2
    };
    D3D12XBOX_ROOT_SIGNATURE_PLAN plan{};
    std::vector<D3D12XBOX_ROOT_PARAMETER_REMAP> remaps;
    uint32_t bad = 0u;
    SX_CHECK_EQ(Plan(params, plan, &remaps, &bad), 0);

    SX_CHECK_EQ(plan.NumParameters, 5u);
    SX_CHECK_EQ(plan.NumTables, 2u);
    SX_CHECK_EQ(plan.NumTablesFromViewHeap, 1u);
    SX_CHECK_EQ(plan.NumTablesFromSamplerHeap, 1u);
    SX_CHECK_EQ(plan.NumRootDescriptors, 2u);
    SX_CHECK_EQ(plan.Total32BitValues, 4u);
    // 4 constants + 1 table + 2 root UAV + 1 sampler table + 2 root CBV.
    SX_CHECK_EQ(plan.Cost, 10u);
    SX_CHECK_EQ(plan.FirstUavRootDescriptor, 2u);

    // Parity: the host slot of the console's parameter n is n, so a title's
    // Set*RootDescriptorTable(n, ...) reaches the parameter it named.
    for (uint32_t i = 0; i < params.size(); ++i) {
        SX_CHECK_EQ(remaps[i].HostSlot, i);
        SX_CHECK_EQ(remaps[i].Kind, params[i].Kind);
        SX_CHECK_EQ(remaps[i].ShaderRegister, params[i].ShaderRegister);
    }
    SX_CHECK_EQ(remaps[0].HostType, static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS));
    SX_CHECK_EQ(remaps[0].NumDescriptors, 4u);   // the constant count
    SX_CHECK_EQ(remaps[0].Cost, 4u);
    SX_CHECK_EQ(remaps[1].HostType, static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE));
    SX_CHECK_EQ(remaps[1].RangeType, D3D12XBOX_DESCRIPTOR_RANGE_SRV);
    SX_CHECK_EQ(remaps[1].HeapType, D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    SX_CHECK_EQ(remaps[1].BaseDescriptor, 0u);
    SX_CHECK_EQ(remaps[1].NumDescriptors, 8u);
    SX_CHECK_EQ(remaps[1].Cost, 1u);
    SX_CHECK_EQ(remaps[2].HostType, static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_UAV));
    SX_CHECK_EQ(remaps[2].Cost, 2u);
    SX_CHECK_EQ(remaps[3].RangeType, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER);
    SX_CHECK_EQ(remaps[3].HeapType, D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    SX_CHECK_EQ(remaps[3].BaseDescriptor, 2u);
    SX_CHECK_EQ(remaps[4].HostType, static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_CBV));
    SX_CHECK_EQ(remaps[4].ShaderRegister, 2u);

    // A signature of nothing but a root CBV still names it as the first UAV of
    // nothing, which is how the compute path learns there is no root UAV.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> only_cbv = {
            RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_CBV, 0u)};
        D3D12XBOX_ROOT_SIGNATURE_PLAN p{};
        SX_CHECK_EQ(Plan(only_cbv, p, nullptr, nullptr), 0);
        SX_CHECK_EQ(p.FirstUavRootDescriptor, 0xFFFFFFFFu);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The plan refuses what the host would refuse
// ---------------------------------------------------------------------------
int TestPlanRefusals() {
    D3D12XBOX_ROOT_SIGNATURE_PLAN plan{};
    std::vector<D3D12XBOX_ROOT_PARAMETER_REMAP> remaps;
    uint32_t bad = 0u;

    // Nothing to plan, and nowhere to put the answer.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> none;
        SX_CHECK_EQ(Plan(none, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> one = {ConstantsParam(0u, 1u)};
        D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 1u;
        desc.Parameters = one.data();
        SX_CHECK_EQ(D3D12XboxPlanBindlessRootSignature(&desc, nullptr, 1u, &plan, &bad), -1);
        SX_CHECK_EQ(D3D12XboxPlanBindlessRootSignature(&desc, nullptr, 0u, &plan, &bad), 0);
        SX_CHECK_EQ(D3D12XboxPlanBindlessRootSignature(&desc, remaps.data(), 1u, nullptr, &bad), -1);
        remaps.assign(1u, D3D12XBOX_ROOT_PARAMETER_REMAP{});
        SX_CHECK_EQ(D3D12XboxPlanBindlessRootSignature(&desc, remaps.data(), 0u, &plan, &bad), -1);
        SX_CHECK_EQ(D3D12XboxPlanBindlessRootSignature(nullptr, remaps.data(), 1u, &plan, &bad), -1);
        desc.Parameters = nullptr;
        SX_CHECK_EQ(D3D12XboxPlanBindlessRootSignature(&desc, remaps.data(), 1u, &plan, &bad), -1);
    }

    // A root-constant parameter of no constants and of too many.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> zero = {ConstantsParam(0u, 0u)};
        bad = 0u;
        SX_CHECK_EQ(Plan(zero, plan, &remaps, &bad), -1);
        SX_CHECK_EQ(bad, 0u);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> too_many = {
            ConstantsParam(0u, D3D12XBOX_ROOT_CONSTANTS_MAX + 1u)};
        SX_CHECK_EQ(Plan(too_many, plan, &remaps, &bad), -1);
        SX_CHECK_EQ(bad, 0u);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> at_limit = {
            ConstantsParam(0u, D3D12XBOX_ROOT_CONSTANTS_MAX)};
        SX_CHECK_EQ(Plan(at_limit, plan, &remaps, &bad), 0);
        SX_CHECK_EQ(plan.Cost, D3D12XBOX_ROOT_CONSTANTS_MAX);
    }

    // A table of no entries, or one whose window wraps the 32-bit index space.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> empty = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 0u)};
        SX_CHECK_EQ(Plan(empty, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> wraps = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0xFFFFFFFFu, 4u)};
        SX_CHECK_EQ(Plan(wraps, plan, &remaps, &bad), -1);
    }

    // A sampler table is the sampler heap and a CBV/SRV/UAV table is the view
    // heap; each of the two crossed cases is refused.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> sampler_in_view = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 4u)};
        SX_CHECK_EQ(Plan(sampler_in_view, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> view_in_sampler = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0u, 4u)};
        SX_CHECK_EQ(Plan(view_in_sampler, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> rtv_heap = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_RTV, 0u, 4u)};
        SX_CHECK_EQ(Plan(rtv_heap, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> bad_range = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER + 1u,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0u, 4u)};
        SX_CHECK_EQ(Plan(bad_range, plan, &remaps, &bad), -1);
    }

    // An unknown parameter kind, a reserved flag that is set, and a visibility
    // the host does not have.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> unknown = {ConstantsParam(0u, 1u)};
        unknown[0].Kind = 9u;
        SX_CHECK_EQ(Plan(unknown, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> flagged = {ConstantsParam(0u, 1u)};
        flagged[0].Flags = 1u;
        SX_CHECK_EQ(Plan(flagged, plan, &remaps, &bad), -1);
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> invisible = {ConstantsParam(0u, 1u)};
        invisible[0].Visibility = 8u;
        SX_CHECK_EQ(Plan(invisible, plan, &remaps, &bad), -1);
        invisible[0].Visibility = 7u;  // mesh: the last the host has
        SX_CHECK_EQ(Plan(invisible, plan, &remaps, &bad), 0);
    }

    // Two parameters of one kind and space may not overlap. A table of eight
    // entries at t0 and a root SRV at t7 collide; the same root SRV at t8 does
    // not. Different register spaces never collide.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> collide = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 8u),
            RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_SRV, 7u)};
        bad = 0u;
        SX_CHECK_EQ(Plan(collide, plan, &remaps, &bad), -1);
        SX_CHECK_EQ(bad, 1u);
        collide[1].ShaderRegister = 8u;
        SX_CHECK_EQ(Plan(collide, plan, &remaps, &bad), 0);
        collide[1].ShaderRegister = 4u;
        collide[1].RegisterSpace = 1u;
        SX_CHECK_EQ(Plan(collide, plan, &remaps, &bad), 0);

        // Two tables of one range type over the same registers collide as well.
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> two_tables = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 4u),
            TableParam(2u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, 4u)};
        bad = 0u;
        SX_CHECK_EQ(Plan(two_tables, plan, &remaps, &bad), -1);
        SX_CHECK_EQ(bad, 1u);
        two_tables[1].ShaderRegister = 4u;
        SX_CHECK_EQ(Plan(two_tables, plan, &remaps, &bad), 0);

        // A CBV table and an SRV table over the same registers are different
        // classes and are both legal.
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> two_classes = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 4u),
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_CBV,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, 4u)};
        SX_CHECK_EQ(Plan(two_classes, plan, &remaps, &bad), 0);
    }

    // The host's budget is 64 DWORDs: 33 root descriptors ask for 66 and the
    // 33rd is where it stops.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> too_costly;
        for (uint32_t i = 0; i < 33u; ++i) {
            too_costly.push_back(RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_CBV, i));
        }
        bad = 0u;
        SX_CHECK_EQ(Plan(too_costly, plan, &remaps, &bad), -1);
        SX_CHECK_EQ(bad, 32u);
        too_costly.pop_back();
        SX_CHECK_EQ(Plan(too_costly, plan, &remaps, &bad), 0);
        SX_CHECK_EQ(plan.Cost, 64u);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Live: a compute shader reads a bindless table the runner staged
// ---------------------------------------------------------------------------
struct LiveDevice {
    uint64_t handle = 0;
    ID3D12Device* native = nullptr;
    ID3D12Resource* buffer = nullptr;
    uint32_t* mapped = nullptr;
    uint64_t buffer_va = 0;
    uint64_t view_heap = 0;
    uint64_t sampler_heap = 0;
    uint32_t view_increment = 0;
};

constexpr uint32_t kRegionBytes = 256;   // one table entry covers 256 bytes
constexpr uint32_t kElemsPerRegion = kRegionBytes / sizeof(uint32_t);
constexpr uint32_t kEntries = 4u;
constexpr uint32_t kSecondWindow = 8u;   // the table's second staged window

// One method of a guest proxy, called the way a title calls it.
template <typename... Args>
intptr_t CallGuest(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

// The console slots this file drives: the device calls that make a guest
// command list, and the list calls the binding paths sit on.
constexpr int kGuestRelease = 2;
constexpr int kGuestDevCreateCommandAllocator = 9;
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestListDrawInstanced = 12;
constexpr int kGuestListDispatch = 14;
constexpr int kGuestListSetDescriptorHeaps = 32;
constexpr int kGuestListSetComputeRootSignature = 33;
constexpr int kGuestListSetGraphicsRootSignature = 34;
constexpr int kGuestListSetGraphicsRootDescriptorTable = 36;

bool CreateLiveDevice(LiveDevice& live) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &live.handle) == 0);
    void* native = nullptr;
    SX_REQUIRE(D3D12XboxGetNativeDevice(live.handle, &native) == 0);
    live.native = static_cast<ID3D12Device*>(native);
    SX_REQUIRE(live.native != nullptr);

    // The buffer the shader reads through the table. It is in an upload heap,
    // which a shader may read and the CPU may fill, so the run has nothing to
    // copy before the table can be pointed at it.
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
    ID3D12Resource* buffer = nullptr;
    if (FAILED(live.native->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(&buffer)))) {
        std::cerr << "[test_d3d12_bindless_root_sig] the read buffer could not be created\n";
        return false;
    }
    live.buffer = buffer;
    const D3D12_RANGE readable{0, 0};
    void* mapped = nullptr;
    if (FAILED(buffer->Map(0, &readable, &mapped)) || !mapped) {
        std::cerr << "[test_d3d12_bindless_root_sig] the read buffer could not be mapped\n";
        return false;
    }
    live.mapped = static_cast<uint32_t*>(mapped);
    live.buffer_va = buffer->GetGPUVirtualAddress();
    SX_REQUIRE(live.buffer_va != 0);
    // A console descriptor names an address, not a resource: the runner's own
    // table is what turns one into the resource the host builds a view from.
    SX_REQUIRE(D3D12XboxRegisterResourceRange(live.handle, buffer, live.buffer_va, desc.Width) == 0);

    D3D12XBOX_DESCRIPTOR_HEAP_DESC view_desc{};
    view_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_desc.NumDescriptors = 16;
    view_desc.ShaderVisible = 1;
    SX_REQUIRE(D3D12XboxCreateDescriptorHeap(live.handle, &view_desc, &live.view_heap) == 0);
    live.view_increment =
        D3D12XboxGetDescriptorHandleIncrementSize(live.handle,
                                                 D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    SX_REQUIRE(live.view_increment > 0);

    D3D12XBOX_DESCRIPTOR_HEAP_DESC sampler_desc{};
    sampler_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_desc.NumDescriptors = 4;
    sampler_desc.ShaderVisible = 1;
    SX_REQUIRE(D3D12XboxCreateDescriptorHeap(live.handle, &sampler_desc, &live.sampler_heap) == 0);
    return true;
}

// Fills one 256-byte region with `seed + e * step`, so a value a shader writes
// back says which region and which element it came from.
void FillRegion(LiveDevice& live, uint32_t region, uint32_t seed, uint32_t step) {
    for (uint32_t e = 0; e < kElemsPerRegion; ++e) {
        live.mapped[region * kElemsPerRegion + e] = seed + e * step;
    }
}

int TestLiveBindlessTableView() {
    LiveDevice live;
    if (!CreateLiveDevice(live)) {
        return 1;
    }

    // Two windows of four table entries: one over regions 0..3, one over
    // regions 4..7. Each entry is a 64-byte console descriptor naming a
    // structured buffer view four bytes wide, so the shader's element index
    // picks a word of the region.
    for (uint32_t region = 0; region < 8u; ++region) {
        FillRegion(live, region, 1000u * region, 1u);
    }
    uint32_t staged = 0;
    const std::vector<uint8_t> window_a = BuildConsoleTable(
        kEntries, 64u, 1u, live.buffer_va, kRegionBytes, kRegionBytes);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    live.handle, live.view_heap, 0u, window_a.data(), window_a.size(), 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes, &staged),
                0);
    SX_CHECK_EQ(staged, kEntries);

    const uint64_t second_va = live.buffer_va + 1024u;
    const std::vector<uint8_t> window_b = BuildConsoleTable(
        kEntries, 64u, 1u, second_va, kRegionBytes, kRegionBytes);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    live.handle, live.view_heap, kSecondWindow, window_b.data(), window_b.size(),
                    64u, 0u, D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes, &staged),
                0);
    SX_CHECK_EQ(staged, kEntries);

    // A table with one descriptor the host cannot take stages none of it.
    {
        std::vector<uint8_t> partly_bad = window_a;
        BuildConsoleDescriptor(partly_bad.data() + 64u * 2u, 64u, 1u, 0u, kRegionBytes);
        uint32_t staged_bad = 0xFFFFFFFFu;
        SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                        live.handle, live.view_heap, 12u, partly_bad.data(), partly_bad.size(), 64u,
                        0u, D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes,
                        &staged_bad),
                    -1);
        SX_CHECK_EQ(staged_bad, 0xFFFFFFFFu);
    }

    // A sampler table lives in the sampler heap and is staged there through the
    // sampler write; the two heaps never mix.
    for (uint32_t i = 0; i < 2u; ++i) {
        uint32_t words[27] = {};
        words[3] = i == 0u ? 2u : 0u;  // linear mips, then point mips
        words[6] = 3u;
        words[7] = 3u;
        words[8] = 3u;
        SX_CHECK_EQ(D3D12XboxWriteConsoleSampler(live.handle, live.sampler_heap, i, words, 1), 0);
    }

    // The console signature: b0 constants, a bindless SRV table, a root UAV the
    // runner fills with the buffer it reads back, and a sampler table.
    std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> params = {
        ConstantsParam(0u, 4u),
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, kEntries),
        RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_UAV, 0u),
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0u, 2u),
    };
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = static_cast<uint32_t>(params.size());
    sig_desc.Parameters = params.data();
    uint64_t rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &sig_desc, &rs), 0);
    SX_CHECK(rs != 0);

    const std::string cs_src = R"(
        cbuffer Params : register(b0) { uint multiplier; uint bias; uint slot; uint pad; };
        StructuredBuffer<uint> Data[4] : register(t0);
        RWByteAddressBuffer Out : register(u0);
        [numthreads(8, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint v = Data[slot].Load(tid.x & 7u);
            Out.Store(tid.x * 4u, v * multiplier + bias);
        }
    )";
    std::vector<uint8_t> cs_dxbc;
    const blackwall::Status compiled =
        blackwall::CompileHlslToDxbc(cs_src, "main", "cs_5_1", cs_dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_d3d12_bindless_root_sig] the compute shader did not compile: "
                  << compiled.message << "\n";
        return 1;
    }
    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = rs;
    pso_desc.CS = {cs_dxbc.data(), cs_dxbc.size()};
    uint64_t pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(live.handle, &pso_desc, &pso), 0);

    // The root constants are bound through the bindless path, which is what
    // makes the dispatch's output depend on it: slot selects the table entry,
    // multiplier and bias are applied to what it read.
    const uint32_t constants[4] = {3u, 100u, 2u, 0u};
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 0u, constants, 4u, 0u), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.view_heap, 0u, kEntries), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 3u, live.sampler_heap, 0u, 2u), 0);

    D3D12XBOX_ROOT_BINDING_INFO info{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.Kind, static_cast<uint32_t>(D3D12XBOX_ROOT_PARAMETER_KIND_TABLE));
    SX_CHECK_EQ(info.Bound, 1u);
    SX_CHECK_EQ(info.BaseDescriptor, 0u);
    SX_CHECK_EQ(info.NumDescriptors, kEntries);
    SX_CHECK(info.TableGpuHandle != 0);
    const uint64_t window_a_handle = info.TableGpuHandle;
    SX_CHECK_EQ(info.AppliedCount, 0u);  // nothing has needed it yet

    uint32_t out[8] = {};
    SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, pso, 1u, 1u, 1u, nullptr, 0u, out,
                                         sizeof(out)),
                0);
    for (uint32_t t = 0; t < 8u; ++t) {
        const uint32_t expected = (2000u + (t & 7u)) * 3u + 100u;  // region 2, element t&7
        SX_CHECK_EQ(out[t], expected);
    }
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.AppliedCount, 1u);
    SX_CHECK_EQ(info.StaleResyncs, 0u);
    SX_CHECK_EQ(info.TableGpuHandle, window_a_handle);

    // The second window is the same heap four entries further in, so its GPU
    // handle is four strides on. The dispatch that follows reads the regions
    // the second window names, which is what proves the window is the heap
    // index the title bound and not the heap start.
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.view_heap, kSecondWindow, kEntries),
                0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.BaseDescriptor, kSecondWindow);
    SX_CHECK_EQ(info.TableGpuHandle,
                window_a_handle + static_cast<uint64_t>(kSecondWindow) * live.view_increment);
    const uint32_t slot_second = 1u;
    const uint32_t constants_b[4] = {5u, 7u, slot_second, 0u};
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 0u, constants_b, 4u, 0u), 0);
    std::memset(out, 0, sizeof(out));
    SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, pso, 1u, 1u, 1u, nullptr, 0u, out,
                                         sizeof(out)),
                0);
    for (uint32_t t = 0; t < 8u; ++t) {
        // Window B entry 1 is region 5, which holds 5000 + e.
        const uint32_t expected = (5000u + (t & 7u)) * 5u + 7u;
        SX_CHECK_EQ(out[t], expected);
    }

    // A heap that was written since the table was bound is re-resolved before
    // the next dispatch, and the dispatch reads what the new staging says.
    FillRegion(live, 5u, 40000u, 3u);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    live.handle, live.view_heap, kSecondWindow, window_b.data(), window_b.size(),
                    64u, 0u, D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes, &staged),
                0);
    std::memset(out, 0, sizeof(out));
    SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, pso, 1u, 1u, 1u, nullptr, 0u, out,
                                         sizeof(out)),
                0);
    for (uint32_t t = 0; t < 8u; ++t) {
        const uint32_t expected = (40000u + (t & 7u) * 3u) * 5u + 7u;
        SX_CHECK_EQ(out[t], expected);
    }
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.StaleResyncs, 1u);
    SX_CHECK_EQ(info.AppliedCount, 3u);

    // What a window that does not fit, a window of the wrong size, an
    // unshader-visible heap, a wrong parameter kind and a crossing heap type are
    // each refused with. None of them may move a binding that is in place.
    D3D12XBOX_DESCRIPTOR_HEAP_DESC hidden_desc{};
    hidden_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hidden_desc.NumDescriptors = 4;
    hidden_desc.ShaderVisible = 0;
    uint64_t hidden_heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(live.handle, &hidden_desc, &hidden_heap), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.view_heap, 13u, kEntries), -1);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.view_heap, 0u, kEntries + 1u), -1);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.sampler_heap, 0u, kEntries), -1);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, hidden_heap, 0u, kEntries), -1);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 0u, live.view_heap, 0u, kEntries), -1);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, 0xDEADBEEFull, 0u, kEntries), -2);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 99u, live.view_heap, 0u, kEntries), -1);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, 0xDEADBEEFull, 1u, live.view_heap, 0u, kEntries),
                -2);
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.BaseDescriptor, kSecondWindow);

    // Root constants that do not fit the parameter, and root descriptors on a
    // parameter that is not one.
    const uint32_t five[5] = {1u, 2u, 3u, 4u, 5u};
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 0u, five, 5u, 0u), -1);
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 0u, five, 1u, 4u), -1);
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 1u, five, 1u, 0u), -1);
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 0u, nullptr, 1u, 0u), -1);
    SX_CHECK_EQ(D3D12XboxSetRootDescriptor(live.handle, rs, 1u, live.buffer_va), -1);
    SX_CHECK_EQ(D3D12XboxSetRootDescriptor(live.handle, rs, 2u, 0u), -1);
    SX_CHECK_EQ(D3D12XboxSetRootDescriptor(live.handle, rs, 2u, live.buffer_va), 0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 2u, &info), 0);
    SX_CHECK_EQ(info.GpuAddress, live.buffer_va);
    SX_CHECK_EQ(info.Kind, static_cast<uint32_t>(D3D12XBOX_ROOT_PARAMETER_KIND_UAV));
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 99u, &info), -1);
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 0u, nullptr), -1);

    D3D12XBOX_ROOT_BINDING_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    // Window A, window B and the re-staging of window B after its data moved.
    SX_CHECK_EQ(stats.DescriptorsStaged, 3ull * kEntries);
    SX_CHECK_EQ(stats.TablesBound, 3ull);   // SRV window A, SRV window B, sampler table
    // A window past the heap, a window of the wrong size, the sampler heap, a
    // heap a shader cannot see, and a parameter that is not a table.
    SX_CHECK_EQ(stats.TablesRefused, 5ull);
    SX_CHECK_EQ(stats.TablesResynced, 1ull);
    SX_CHECK_EQ(stats.ConstantsBound, 2ull);
    SX_CHECK_EQ(stats.RootDescriptorsBound, 1ull);
    SX_CHECK_EQ(stats.DispatchesApplied, 3ull);

    // A signature the plan refuses is never built, and one for a device that is
    // not there is not found.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> bad_params = {
            TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER,
                       D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, 4u)};
        D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC bad_desc{};
        bad_desc.NumParameters = 1u;
        bad_desc.Parameters = bad_params.data();
        uint64_t bad_rs = 0xFFFFu;
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &bad_desc, &bad_rs), -1);
        SX_CHECK_EQ(bad_rs, 0ull);
        bad_params[0] = ConstantsParam(0u, 2u);
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(0xDEADBEEFull, &bad_desc, &bad_rs), -2);
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, nullptr, &bad_rs), -1);
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &bad_desc, nullptr), -1);

        // An untrusted parameter count is refused before any array is sized
        // from it. The count is the title's, so 0xFFFFFFFF must be a refusal
        // like any other: sizing the remap array from it first asks the process
        // for 206 GB and takes the runner down instead of returning -1.
        D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC huge_desc{};
        huge_desc.NumParameters = 0xFFFFFFFFu;
        huge_desc.Parameters = bad_params.data();
        uint64_t huge_rs = 0xFFFFu;
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &huge_desc, &huge_rs), -1);
        SX_CHECK_EQ(huge_rs, 0ull);
        // The bound is the host's own root signature budget, so one past it is
        // refused too, and an empty signature as well.
        huge_desc.NumParameters = D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT + 1u;
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &huge_desc, &huge_rs), -1);
        huge_desc.NumParameters = 0u;
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &huge_desc, &huge_rs), -1);
        huge_desc.NumParameters = 0xFFFFFFFFu;
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(0xDEADBEEFull, &huge_desc, &huge_rs), -1);
    }

    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, hidden_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.view_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.sampler_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(live.handle, rs), 0);

    live.buffer->Unmap(0, nullptr);
    live.buffer->Release();
    live.native->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(live.handle), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Live: the graphics path publishes a remapped signature before its draw
// ---------------------------------------------------------------------------
int TestLiveGraphicsRemap() {
    LiveDevice live;
    if (!CreateLiveDevice(live)) {
        return 1;
    }
    constexpr uint32_t kWidth = 96;
    constexpr uint32_t kHeight = 96;

    std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> params = {
        ConstantsParam(0u, 4u),
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, kEntries),
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER, 0u, 2u),
    };
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = static_cast<uint32_t>(params.size());
    sig_desc.Parameters = params.data();
    uint64_t rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &sig_desc, &rs), 0);

    // The triangle the shader pipeline test draws, so the remapped signature has
    // a real draw to publish before.
    const std::string vs_src = R"(
        struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
        VSOut main(uint vid : SV_VertexID) {
            float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
            float4 c[3] = { float4(0.8, 0.4, 1.0, 1.0), float4(0.4, 0.2, 0.9, 1.0),
                            float4(0.2, 0.8, 0.9, 1.0) };
            VSOut o;
            o.pos = float4(p[vid], 0.0, 1.0);
            o.col = c[vid];
            return o;
        }
    )";
    const std::string ps_src = R"(
        struct PSIn { float4 pos : SV_POSITION; float4 col : COLOR0; };
        float4 main(PSIn i) : SV_TARGET { return i.col; }
    )";
    std::vector<uint8_t> vs_dxbc, ps_dxbc;
    SX_REQUIRE(blackwall::CompileHlslToDxbc(vs_src, "main", "vs_5_0", vs_dxbc).ok());
    SX_REQUIRE(blackwall::CompileHlslToDxbc(ps_src, "main", "ps_5_0", ps_dxbc).ok());

    D3D12XBOX_GRAPHICS_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = rs;
    pso_desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
    pso_desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
    pso_desc.RtvFormat = 28u;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint64_t pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(live.handle, &pso_desc, &pso), 0);

    uint32_t staged = 0;
    const std::vector<uint8_t> window = BuildConsoleTable(kEntries, 64u, 1u, live.buffer_va,
                                                          kRegionBytes, kRegionBytes);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    live.handle, live.view_heap, 0u, window.data(), window.size(), 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes, &staged),
                0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.view_heap, 0u, kEntries), 0);

    uint64_t first = 0, second = 0;
    SX_CHECK_EQ(D3D12XboxRenderWithPipelineState(live.handle, pso, kWidth, kHeight, 3u, nullptr,
                                                &first),
                0);
    SX_CHECK_EQ(D3D12XboxRenderWithPipelineState(live.handle, pso, kWidth, kHeight, 3u, nullptr,
                                                &second),
                0);
    SX_CHECK(first != 0);
    // The remapped signature draws the same frame twice: the draw is real, not
    // skipped because a table could not be published.
    SX_CHECK_EQ(first, second);

    D3D12XBOX_ROOT_BINDING_INFO info{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.AppliedCount, 2u);  // one publication per draw

    D3D12XBOX_ROOT_BINDING_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.DrawsApplied, 2ull);

    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(live.handle, rs), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.view_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.sampler_heap), 0);
    live.buffer->Unmap(0, nullptr);
    live.buffer->Release();
    live.native->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(live.handle), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Live: a guest command list publishes a bindless signature before its draw or
// its dispatch
// ---------------------------------------------------------------------------
int TestGuestComFlush() {
    LiveDevice live;
    if (!CreateLiveDevice(live)) {
        return 1;
    }
    // One window of four table entries over regions 0..3, as the compute half
    // builds: the table this run publishes is a real window of a real heap.
    for (uint32_t region = 0; region < kEntries; ++region) {
        FillRegion(live, region, 100u * region, 1u);
    }
    uint32_t staged = 0;
    const std::vector<uint8_t> window = BuildConsoleTable(kEntries, 64u, 1u, live.buffer_va,
                                                         kRegionBytes, kRegionBytes);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    live.handle, live.view_heap, 0u, window.data(), window.size(), 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes, &staged),
                0);
    SX_CHECK_EQ(staged, kEntries);

    std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> params = {
        ConstantsParam(0u, 4u),
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, kEntries),
    };
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = static_cast<uint32_t>(params.size());
    sig_desc.Parameters = params.data();
    uint64_t rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &sig_desc, &rs), 0);
    const uint32_t constants[4] = {7u, 9u, 11u, 13u};
    SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs, 0u, constants, 4u, 0u), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 1u, live.view_heap, 0u, kEntries), 0);

    // The guest half: the object a title would set as its root signature, and a
    // command list made by the title-facing device proxy on the same host
    // device.
    void* rs_object = nullptr;
    SX_CHECK_EQ(D3D12XboxGetBindlessRootSignatureObject(live.handle, rs, &rs_object), 0);
    SX_CHECK(rs_object != nullptr);
    void* guest_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(live.handle, &guest_device), 0);
    SX_CHECK(guest_device != nullptr);
    void* allocator = nullptr;
    void* list = nullptr;
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateCommandAllocator,
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                         &allocator) == 0 &&
               allocator != nullptr);
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list) == 0 &&
               list != nullptr);

    D3D12XBOX_ROOT_BINDING_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    // Control: a list that was never given the signature publishes nothing.
    SX_CHECK_EQ(CallGuest(list, kGuestListDispatch, uintptr_t{1}, uintptr_t{1}, uintptr_t{1}), 0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.DispatchesApplied, 0ull);
    SX_CHECK_EQ(stats.DrawsApplied, 0ull);

    // The compute side: the recorded constants and the recorded table are
    // published on the guest list, immediately before its dispatch.
    SX_CHECK_EQ(CallGuest(list, kGuestListSetComputeRootSignature, rs_object, uintptr_t{0},
                          uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallGuest(list, kGuestListDispatch, uintptr_t{4}, uintptr_t{1}, uintptr_t{1}), 0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.DispatchesApplied, 1ull);

    D3D12XBOX_ROOT_BINDING_INFO info{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 0u, &info), 0);
    SX_CHECK_EQ(info.Bound, 1u);
    SX_CHECK_EQ(info.Num32BitValues, 4u);
    SX_CHECK_EQ(info.AppliedCount, 1u);  // the dispatch published the constants
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.Bound, 1u);
    SX_CHECK(info.TableGpuHandle != 0ull);
    SX_CHECK_EQ(info.AppliedCount, 1u);  // and the table, resolved from its heap

    // The graphics side publishes the same signature's bindings before a draw.
    SX_CHECK_EQ(CallGuest(list, kGuestListSetGraphicsRootSignature, rs_object, uintptr_t{0},
                          uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallGuest(list, kGuestListDrawInstanced, uintptr_t{3}, uintptr_t{1}, uintptr_t{0},
                          uintptr_t{0}),
                0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.DrawsApplied, 1ull);
    SX_CHECK_EQ(D3D12XboxGetRootBindingInfo(live.handle, rs, 1u, &info), 0);
    SX_CHECK_EQ(info.AppliedCount, 2u);

    // A raw table the guest recorded is re-published at the next draw, and one
    // recorded before a descriptor heap switch is dropped: the handle it names
    // belongs to the set that was just replaced.
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    const uint64_t republished = stats.GuestTablesRepublished;
    const uint64_t dropped = stats.GuestTablesDropped;
    SX_CHECK_EQ(CallGuest(list, kGuestListSetGraphicsRootDescriptorTable, uintptr_t{0},
                          uintptr_t{0x1234u}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallGuest(list, kGuestListDrawInstanced, uintptr_t{3}, uintptr_t{1}, uintptr_t{0},
                          uintptr_t{0}),
                0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.GuestTablesRepublished, republished + 1ull);
    SX_CHECK_EQ(stats.GuestTablesDropped, dropped);

    SX_CHECK_EQ(CallGuest(list, kGuestListSetGraphicsRootDescriptorTable, uintptr_t{0},
                          uintptr_t{0x5678u}, uintptr_t{0}),
                0);
    void* heaps[1] = {nullptr};  // the set is replaced, whatever it holds
    SX_CHECK_EQ(CallGuest(list, kGuestListSetDescriptorHeaps, uintptr_t{1},
                          static_cast<void*>(heaps), uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallGuest(list, kGuestListDrawInstanced, uintptr_t{3}, uintptr_t{1}, uintptr_t{0},
                          uintptr_t{0}),
                0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.GuestTablesRepublished, republished + 1ull);  // nothing new
    SX_CHECK_EQ(stats.GuestTablesDropped, dropped + 1ull);

    // A slot no host signature can have is not kept, so the record stays
    // bounded by the signature a guest can build instead of growing with every
    // slot it names.
    SX_CHECK_EQ(CallGuest(list, kGuestListSetGraphicsRootDescriptorTable, uintptr_t{1000},
                          uintptr_t{0x9ABCu}, uintptr_t{0}),
                0);
    SX_CHECK_EQ(CallGuest(list, kGuestListDrawInstanced, uintptr_t{3}, uintptr_t{1}, uintptr_t{0},
                          uintptr_t{0}),
                0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.GuestTablesRepublished, republished + 1ull);

    CallGuest(list, kGuestRelease);
    CallGuest(allocator, kGuestRelease);
    CallGuest(guest_device, kGuestRelease);
    CallGuest(rs_object, kGuestRelease);

    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(live.handle, rs), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.view_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.sampler_heap), 0);
    live.buffer->Unmap(0, nullptr);
    live.buffer->Release();
    live.native->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(live.handle), 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Issue #772: the table-indirection metadata buffer at the root parameter the
// plan names, behind BLACKWALL_TABLE_INDIRECTION_METADATA (class B, off)
// ---------------------------------------------------------------------------

int SetMetadataSwitch(const char* value) {
#if defined(_WIN32)
    return _putenv_s("BLACKWALL_TABLE_INDIRECTION_METADATA", value);
#else
    (void)value;
    return 0;
#endif
}

#if defined(_WIN32)
using DxcCreateInstanceFn = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);

// The Windows SDK keeps dxcompiler.dll in the newest versioned bin folder, the
// same probe the BCPack GPU kernels use. Null when no compiler is installed.
HMODULE LoadDxCompilerForTest() {
    HMODULE module = LoadLibraryW(L"dxcompiler.dll");
    if (module) {
        return module;
    }
    char program_files[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramFiles(x86)", program_files, MAX_PATH) == 0) {
        return nullptr;
    }
    char pattern[MAX_PATH] = {};
    std::snprintf(pattern, sizeof(pattern), "%s\\Windows Kits\\10\\bin\\*", program_files);
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    char newest[MAX_PATH] = {};
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            continue;
        }
        if (std::strncmp(found.cFileName, "10.", 2) != 0) {
            continue;
        }
        char candidate[MAX_PATH] = {};
        std::snprintf(candidate, sizeof(candidate),
                      "%s\\Windows Kits\\10\\bin\\%s\\x64\\dxcompiler.dll", program_files,
                      found.cFileName);
        if (std::strcmp(candidate, newest) > 0) {
            std::memcpy(newest, candidate, sizeof(candidate));
        }
    } while (FindNextFileA(search, &found));
    FindClose(search);
    if (newest[0] == '\0') {
        return nullptr;
    }
    return LoadLibraryA(newest);
}

// Compiles one HLSL entry point at shader model 6.6 through DXC. False when no
// compiler is installed or the compile fails, so the caller can skip the DXIL
// half and still run the DXBC half.
bool CompileHlslToDxil66(const std::string& source, const char* entry,
                         std::vector<uint8_t>& out_bytecode) {
    out_bytecode.clear();
    static HMODULE module = LoadDxCompilerForTest();
    if (!module) {
        return false;
    }
    const auto create = reinterpret_cast<DxcCreateInstanceFn>(
        reinterpret_cast<void*>(GetProcAddress(module, "DxcCreateInstance")));
    if (!create) {
        return false;
    }
    IDxcCompiler3* compiler = nullptr;
    if (FAILED(create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3),
                      reinterpret_cast<void**>(&compiler))) ||
        !compiler) {
        return false;
    }
    DxcBuffer buffer = {};
    buffer.Ptr = source.data();
    buffer.Size = source.size();
    buffer.Encoding = 0;
    wchar_t entry_wide[64] = {};
    MultiByteToWideChar(CP_UTF8, 0, entry, -1, entry_wide, 64);
    LPCWSTR arguments[] = {L"-E", entry_wide, L"-T", L"cs_6_6"};
    IDxcOperationResult* result = nullptr;
    const HRESULT hr = compiler->Compile(&buffer, arguments, 4, nullptr,
                                         __uuidof(IDxcOperationResult),
                                         reinterpret_cast<void**>(&result));
    compiler->Release();
    if (FAILED(hr) || !result) {
        return false;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    bool ok = false;
    if (SUCCEEDED(status)) {
        IDxcBlob* blob = nullptr;
        if (SUCCEEDED(result->GetResult(&blob)) && blob) {
            const auto* bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
            out_bytecode.assign(bytes, bytes + blob->GetBufferSize());
            ok = true;
            blob->Release();
        }
    }
    result->Release();
    return ok;
}
#else
bool CompileHlslToDxil66(const std::string&, const char*, std::vector<uint8_t>&) {
    return false;
}
#endif

int TestTableIndirectionMetadataBind() {
    LiveDevice live;
    if (!CreateLiveDevice(live)) {
        return 1;
    }
    for (uint32_t region = 0; region < kEntries; ++region) {
        FillRegion(live, region, 100u * region, 1u);
    }
    uint32_t staged = 0;
    const std::vector<uint8_t> window_a = BuildConsoleTable(kEntries, 64u, 1u, live.buffer_va,
                                                           kRegionBytes, kRegionBytes);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    live.handle, live.view_heap, 0u, window_a.data(), window_a.size(), 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_STRUCTURED_BUFFER, 4u, kRegionBytes, &staged),
                0);
    SX_CHECK_EQ(staged, kEntries);

    std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> params = {
        TableParam(0u, D3D12XBOX_DESCRIPTOR_RANGE_SRV,
                   D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 0u, kEntries),
        RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_UAV, 0u),
    };
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = static_cast<uint32_t>(params.size());
    sig_desc.Parameters = params.data();

    // The plan the shim is expected to ask for: the host stride of the view
    // heap the table lives in, and the root parameter after the console's two.
    const blackwall::gpu::d3d12x::TableIndirectionPlan plan =
        blackwall::gpu::d3d12x::PlanTableIndirection(kEntries, live.view_increment,
                                                     static_cast<uint32_t>(params.size()));
    SX_CHECK(plan.ok);
    SX_CHECK_EQ(plan.root_parameter, static_cast<uint32_t>(params.size()));

    // Switch off (the default): a bindless signature is the console's own, the
    // table binds as before and no metadata buffer is made or bound.
    SX_CHECK_EQ(SetMetadataSwitch(""), 0);
    uint64_t rs_off = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &sig_desc, &rs_off), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs_off, 0u, live.view_heap, 0u, kEntries), 0);
    D3D12XBOX_ROOT_BINDING_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.TablesBound, 1ull);
    SX_CHECK_EQ(stats.TableMetadataBound, 0ull);
    SX_CHECK_EQ(stats.TableMetadataRefused, 0ull);

    // Switch armed: the signature carries the metadata parameter after the
    // console's own, and a table bind writes the plan's words into the upload
    // buffer the metadata root parameter names.
    SX_CHECK_EQ(SetMetadataSwitch("1"), 0);
    uint64_t rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &sig_desc, &rs), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 0u, live.view_heap, 0u, kEntries), 0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.TableMetadataBound, 1ull);
    SX_CHECK_EQ(stats.TableMetadataRefused, 0ull);

    const std::string cs_src = R"(
        StructuredBuffer<uint> Meta : register(t253);
        RWByteAddressBuffer Out : register(u0);
        [numthreads(8, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            uint base = (tid.x & 3u) * 3u;
            Out.Store(tid.x * 16u + 0u, Meta[base + 0u]);
            Out.Store(tid.x * 16u + 4u, Meta[base + 1u]);
            Out.Store(tid.x * 16u + 8u, Meta[base + 2u]);
            Out.Store(tid.x * 16u + 12u, 0xFFFFFFFFu);
        }
    )";
    std::vector<uint8_t> cs_dxbc;
    const blackwall::Status compiled =
        blackwall::CompileHlslToDxbc(cs_src, "main", "cs_5_1", cs_dxbc);
    if (!compiled.ok()) {
        std::cerr << "[test_d3d12_bindless_root_sig] the metadata shader did not compile: "
                  << compiled.message << "\n";
        return 1;
    }
    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = rs;
    pso_desc.CS = {cs_dxbc.data(), cs_dxbc.size()};
    uint64_t pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(live.handle, &pso_desc, &pso), 0);

    std::vector<uint32_t> out(8u * 4u, 0u);
    SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, pso, 1u, 1u, 1u, nullptr, 0u, out.data(),
                                         static_cast<uint32_t>(out.size() * sizeof(uint32_t))),
                0);
    for (uint32_t t = 0; t < 8u; ++t) {
        const uint32_t slot_index = t & 3u;
        SX_CHECK_EQ(out[t * 4u + 0u], plan.slots[slot_index].alignment_shift);
        SX_CHECK_EQ(out[t * 4u + 1u], plan.slots[slot_index].stride);
        SX_CHECK_EQ(out[t * 4u + 2u], 0u);
        SX_CHECK_EQ(out[t * 4u + 3u], 0xFFFFFFFFu);
    }

    // A second bind replaces the previous metadata buffer, and the dispatch
    // reads the values the plan produced for the new window as well.
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs, 0u, live.view_heap, kSecondWindow, kEntries),
                0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.TableMetadataBound, 2ull);
    SX_CHECK_EQ(stats.TableMetadataRefused, 0ull);
    std::fill(out.begin(), out.end(), 0u);
    SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, pso, 1u, 1u, 1u, nullptr, 0u, out.data(),
                                         static_cast<uint32_t>(out.size() * sizeof(uint32_t))),
                0);
    for (uint32_t t = 0; t < 8u; ++t) {
        SX_CHECK_EQ(out[t * 4u + 0u], plan.slots[t & 3u].alignment_shift);
        SX_CHECK_EQ(out[t * 4u + 1u], plan.slots[t & 3u].stride);
    }

    // The DXIL half: the same shader at shader model 6.6, judged by dxil.dll
    // when both the compiler and the validator are on the host, and run when
    // the host accepts a 6.6 compute state.
    std::vector<uint8_t> cs_dxil;
    if (CompileHlslToDxil66(cs_src, "main", cs_dxil)) {
        const blackwall::dxil::DxilValidationResult verdict =
            blackwall::dxil::ValidateDxbcContainer(cs_dxil);
        if (verdict.available) {
            if (!verdict.passed) {
                std::cerr << "[test_d3d12_bindless_root_sig] DXIL validation refused the "
                             "metadata shader: "
                          << verdict.error << "\n";
            }
            SX_CHECK(verdict.passed);
        } else {
            blackwall::test::ReportSkippedPart(kTestName, "dxil-validation",
                                               "dxil.dll not found (" + verdict.error + ")");
            ++g_skipped_parts;
        }
        D3D12XBOX_COMPUTE_PSO_DESC dxil_desc{};
        dxil_desc.RootSignatureHandle = rs;
        dxil_desc.CS = {cs_dxil.data(), cs_dxil.size()};
        uint64_t dxil_pso = 0;
        if (D3D12XboxCreateComputePipelineState(live.handle, &dxil_desc, &dxil_pso) == 0) {
            std::fill(out.begin(), out.end(), 0u);
            SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, dxil_pso, 1u, 1u, 1u, nullptr, 0u,
                                                 out.data(),
                                                 static_cast<uint32_t>(out.size() *
                                                                       sizeof(uint32_t))),
                        0);
            for (uint32_t t = 0; t < 8u; ++t) {
                SX_CHECK_EQ(out[t * 4u + 0u], plan.slots[t & 3u].alignment_shift);
                SX_CHECK_EQ(out[t * 4u + 1u], plan.slots[t & 3u].stride);
            }
            SX_CHECK_EQ(D3D12XboxDestroyPipelineState(live.handle, dxil_pso), 0);
        } else {
            blackwall::test::ReportSkippedPart(kTestName, "cs-6-6-compute-state",
                                               "the host refused a cs_6_6 compute state for the "
                                               "metadata shader");
            ++g_skipped_parts;
        }
    }

    // With no bindless table nothing changes even while the switch is armed: a
    // signature of only constants and a root UAV gets no metadata parameter,
    // nothing is bound there and the dispatch is the one it was.
    {
        std::vector<D3D12XBOX_ROOT_PARAMETER_DESC> no_table = {
            ConstantsParam(0u, 4u),
            RootDescriptorParam(D3D12XBOX_ROOT_PARAMETER_KIND_UAV, 0u),
        };
        D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC no_table_desc{};
        no_table_desc.NumParameters = static_cast<uint32_t>(no_table.size());
        no_table_desc.Parameters = no_table.data();
        uint64_t rs_no_table = 0;
        SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(live.handle, &no_table_desc, &rs_no_table),
                    0);
        const uint32_t constants[4] = {0x1234ABCDu, 0u, 0u, 0u};
        SX_CHECK_EQ(D3D12XboxSetRootConstants(live.handle, rs_no_table, 0u, constants, 4u, 0u), 0);
        const std::string plain_src = R"(
            cbuffer Params : register(b0) { uint value; uint pad0; uint pad1; uint pad2; };
            RWByteAddressBuffer Out : register(u0);
            [numthreads(1, 1, 1)]
            void main() { Out.Store(0, value); }
        )";
        std::vector<uint8_t> plain_dxbc;
        SX_REQUIRE(blackwall::CompileHlslToDxbc(plain_src, "main", "cs_5_1", plain_dxbc).ok());
        D3D12XBOX_COMPUTE_PSO_DESC plain_desc{};
        plain_desc.RootSignatureHandle = rs_no_table;
        plain_desc.CS = {plain_dxbc.data(), plain_dxbc.size()};
        uint64_t plain_pso = 0;
        SX_CHECK_EQ(D3D12XboxCreateComputePipelineState(live.handle, &plain_desc, &plain_pso), 0);
        uint32_t plain_out = 0;
        SX_CHECK_EQ(D3D12XboxDispatchCompute(live.handle, plain_pso, 1u, 1u, 1u, nullptr, 0u,
                                             &plain_out, sizeof(plain_out)),
                    0);
        SX_CHECK_EQ(plain_out, 0x1234ABCDu);
        SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
        SX_CHECK_EQ(stats.TableMetadataBound, 2ull);
        SX_CHECK_EQ(stats.TableMetadataRefused, 0ull);
        SX_CHECK_EQ(D3D12XboxDestroyPipelineState(live.handle, plain_pso), 0);
        SX_CHECK_EQ(D3D12XboxDestroyRootSignature(live.handle, rs_no_table), 0);
    }

    // A signature built with the switch off has no metadata parameter, so a
    // table bound to it while the switch is later armed is refused the
    // metadata bind and counted, and never handed a slot the host lacks.
    SX_CHECK_EQ(D3D12XboxSetRootTable(live.handle, rs_off, 0u, live.view_heap, 0u, kEntries), 0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(live.handle, &stats), 0);
    SX_CHECK_EQ(stats.TableMetadataBound, 2ull);
    SX_CHECK_EQ(stats.TableMetadataRefused, 1ull);

    SX_CHECK_EQ(SetMetadataSwitch(""), 0);
    SX_CHECK_EQ(D3D12XboxDestroyPipelineState(live.handle, pso), 0);
    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(live.handle, rs), 0);
    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(live.handle, rs_off), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.view_heap), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(live.handle, live.sampler_heap), 0);
    live.buffer->Unmap(0, nullptr);
    live.buffer->Release();
    live.native->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(live.handle), 0);
    return 0;
}

}  // namespace

int main() {
    if (TestPlanKeepsConsoleOrder() != 0) return 1;
    if (TestPlanRefusals() != 0) return 1;
    if (TestLiveBindlessTableView() != 0) return 1;
    if (TestLiveGraphicsRemap() != 0) return 1;
    if (TestGuestComFlush() != 0) return 1;
    if (TestTableIndirectionMetadataBind() != 0) return 1;

    if (g_skipped_parts != 0) {
        blackwall::test::ReportSkipSummary(
            kTestName, g_skipped_parts < kTrackedParts ? kTrackedParts - g_skipped_parts : 0u,
            g_skipped_parts);
    }
    std::cout << "[PASS] test_d3d12_bindless_root_sig\n";
    return 0;
}
