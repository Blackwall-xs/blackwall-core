// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/dred_forensics.h"
#include "blackwall/gpu/d3d12x_out_of_line.h"
#include "blackwall/gpu/d3d12x_translate.h"
#include "blackwall/gpu/shader_ir.h"
#include "blackwall/gpu/pipeline_pool.h"
#include "blackwall/gpu/pipeline_warmup.h"
#include "blackwall/gpu/frame_capture.h"
#include "blackwall/runtime/av_trace.h"

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_d3d12_xs_abi] FAILED: " #cond                   \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                       \
    do {                                                                        \
        const auto _a = (a);                                                    \
        const auto _b = (b);                                                    \
        if (!(_a == _b)) {                                                      \
            std::cerr << "[test_d3d12_xs_abi] FAILED: " #a " == " #b            \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__ \
                      << "\n";                                                  \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <io.h>
#endif

// Issue #936: a counting allocator for the non-throwing proxy slot test. The
// guard adds no allocation on the path a call that does not throw takes, so
// the test arms this counter around one guarded slot call and requires zero
// C++ allocations. Everything else in the test keeps working as before; the
// deletes free what malloc handed out.
std::atomic<bool> g_count_allocations{false};
std::atomic<uint64_t> g_allocation_count{0};

void* CountedAllocate(std::size_t size) {
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocation_count.fetch_add(1, std::memory_order_relaxed);
    }
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) throw std::bad_alloc();
    return memory;
}

void* operator new(std::size_t size) { return CountedAllocate(size); }
void* operator new[](std::size_t size) { return CountedAllocate(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

uint32_t ConsoleFloatBits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

SCARLETT_BVH_TRIANGLE MakeTri(float z, float r, float g, float b) {
    SCARLETT_BVH_TRIANGLE t{};
    t.v0[0] = -1.0f; t.v0[1] = -1.0f; t.v0[2] = z;
    t.v1[0] =  1.0f; t.v1[1] = -1.0f; t.v1[2] = z;
    t.v2[0] =  0.0f; t.v2[1] =  1.0f; t.v2[2] = z;
    t.color[0] = r; t.color[1] = g; t.color[2] = b;
    t.reflectivity = 0.25f;
    return t;
}

}  // namespace

#if defined(_WIN32)
namespace {

// The guest COM vtable slots this file drives. They are the positions the shim
// installs (see BuildXboxDeviceProxyVtable and BuildCmdListVtable); a slot the
// host has no method for answers E_NOTIMPL, so a case that expects any other
// answer is also the check that the slot was really wired.
template <typename... Args>
intptr_t CallSlot(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t (*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kRelease = 2;
// Issue #844: the shared object prefix (slots 3 to 5 private data, 6 SetName),
// the IDXGI device's interface query and the two creation slots the live
// checks below drive.
constexpr int kQueryInterface = 0;
constexpr int kSlotGetPrivateData = 3;
constexpr int kSlotSetPrivateData = 4;
constexpr int kSlotSetPrivateDataInterface = 5;
constexpr int kSlotSetName = 6;
constexpr int kDevCreateCommandListX = 73;
constexpr int kDevCreatePipelineLibrary = 44;

constexpr int kDevCreateCommandQueue = 8;
constexpr int kDevCreateCommandAllocator = 9;
constexpr int kDevCreateCommandList = 12;
constexpr int kDevCreateDescriptorHeap = 14;
constexpr int kDevCreateRenderTargetView = 20;
constexpr int kDevCreateHeap = 28;
constexpr int kDevCreateQueryHeap = 39;
constexpr int kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36;
constexpr int kDevGetResourceTiling = 42;
constexpr int kDevCreatePipelineState = 47;
constexpr int kDevCreateCommittedResource1 = 53;
// Slot 61 is the console's sampler creation (the call site passes a
// description and a record, not a state-object shape), so it gets its own
// constant rather than reusing the state-object slot's name.
constexpr int kDevCreateSamplerX = 61;
constexpr int kDevGetRaytracingPrebuildInfo = 62;
constexpr int kDevGetResourceAllocationInfo2 = 67;
constexpr int kDevCreateCommittedResource2 = 70;
constexpr int kDevCreatePlacedResource1 = 71;
constexpr int kDevCreatePlacedResource2 = 72;
constexpr int kDevCheckFeatureSupport = 13;
constexpr int kDevSetResidencyPriority = 45;
constexpr int kDevSuspendX = 84;
constexpr int kDevResumeX = 85;

constexpr int kResGetHeapProperties = 14;
constexpr int kResWriteToSubresource = 12;
constexpr int kResReadFromSubresource = 13;

constexpr int kListResolveSubresource = 19;
constexpr int kListExecuteBundle = 27;
constexpr int kListBeginQuery = 28;
constexpr int kListEndQuery = 29;
constexpr int kListResolveQueryData = 30;
constexpr int kListSetPredication = 31;
constexpr int kListClearUavUint = 53;
constexpr int kListClearUavFloat = 54;
constexpr int kListDiscardResource = 55;
constexpr int kListBeginRenderPass = 56;
constexpr int kListEndRenderPass = 57;
constexpr int kListOMSetDepthBounds = 65;
constexpr int kListResolveSubresourceRegion = 66;
constexpr int kListBuildRaytracingAs = 71;
constexpr int kListEmitPostbuildInfo = 72;
constexpr int kListCopyRaytracingAs = 73;
constexpr int kListSetPipelineState1 = 74;
constexpr int kListDispatchRays = 75;
constexpr int kListRSSetShadingRate = 76;
constexpr int kListRSSetShadingRateImage = 77;
constexpr int kListDispatchMesh = 78;
constexpr int kListEnhancedBarrier = 79;
constexpr int kListWaitForValue = 87;
constexpr int kListClose = 9;
constexpr int kFenceGetCompletedValue = 8;

constexpr int kQueueExecuteCommandLists = 10;
constexpr int kQueueSignal = 14;
constexpr int kQueueWait = 15;
constexpr int kQueueGetTimestampFrequency = 16;
constexpr int kQueueGetClockCalibration = 17;
constexpr int kQueueGetDesc = 18;
// The later SDK inserts two methods ahead of Signal, so each method after them
// sits two slots further on.
constexpr int kQueueV4Signal = 16;
constexpr int kQueueV4Wait = 17;
constexpr int kQueueV4GetTimestampFrequency = 18;
constexpr int kQueueV4GetClockCalibration = 19;
constexpr int kQueueV4GetDesc = 20;
constexpr int kListV4DispatchMesh = 80;

// HRESULTs reach the guest as the shim's handlers return them: cast through
// int32_t, so the value is sign-extended to the pointer width. A constant that
// zero-extends would never compare equal to a real answer, and every equality
// check against it would pass vacuously.
constexpr intptr_t kNotImplemented = static_cast<intptr_t>(static_cast<int32_t>(0x80004001u));
constexpr intptr_t kInvalidArg = static_cast<intptr_t>(static_cast<int32_t>(0x80070057u));

#define ASSERT_OK(expr)                                                             do {                                                                                const intptr_t _hr = (expr);                                                    SX_CHECK_EQ(_hr, intptr_t{0});                                              } while (0)

int CreateParityDevice(uint32_t version, void** out_device) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = version;
    params.PreferWarp = 1;
    const IID iid = __uuidof(ID3D12Device);
    return D3D12XboxCreateDevice(nullptr, &params, &iid, out_device);
}

void ReleaseGuest(void* object) {
    if (object) CallSlot(object, kRelease);
}

// Issue #844: the GUIDs the private-data trio checks store and look up.
constexpr GUID kAbiPrivateGuid = {
    0x84a1c0deu, 0x5b6cu, 0x4e7du, {0x81, 0x02, 0x13, 0x24, 0x35, 0x46, 0x57, 0x68}};
constexpr GUID kAbiPrivateMissingGuid = {
    0x84a1c0dfu, 0x5b6cu, 0x4e7du, {0x81, 0x03, 0x13, 0x24, 0x35, 0x46, 0x57, 0x68}};

// Drives the private-data trio of one proxy table: a stored payload comes back
// byte for byte, an unknown GUID is refused without the probe's E_NOTIMPL, and
// the interface setter stores the pointer it was handed. `dxgi_object` selects
// IDXGIObject order (SetPrivateData, SetPrivateDataInterface, GetPrivateData at
// 3 to 5); every other table keeps ID3D12Object order (GetPrivateData,
// SetPrivateData, SetPrivateDataInterface). `interface_object` is an object
// whose slots 1 and 2 are AddRef and Release, so the host can hold it.
int CheckPrivateDataTrio(void* object, void* interface_object, const char* who,
                         bool dxgi_object) {
    SX_CHECK(object != nullptr);
    const int kGet = dxgi_object ? 5 : kSlotGetPrivateData;
    const int kSet = dxgi_object ? 3 : kSlotSetPrivateData;
    const int kSetInterface = dxgi_object ? 4 : kSlotSetPrivateDataInterface;
    uint8_t payload[16];
    for (uint32_t i = 0; i < 16; ++i) payload[i] = static_cast<uint8_t>(0xC0u + i);
    SX_CHECK_EQ((CallSlot(object, kSet, &kAbiPrivateGuid, uintptr_t{sizeof(payload)}, payload)),
                intptr_t{0});
    uint8_t readback[16] = {};
    uint32_t size = sizeof(readback);
    SX_CHECK_EQ((CallSlot(object, kGet, &kAbiPrivateGuid, &size, readback)), intptr_t{0});
    SX_CHECK_EQ(size, static_cast<uint32_t>(sizeof(payload)));
    SX_CHECK(std::memcmp(payload, readback, sizeof(payload)) == 0);

    uint32_t missing_size = sizeof(readback);
    const intptr_t missing_hr =
        CallSlot(object, kGet, &kAbiPrivateMissingGuid, &missing_size, readback);
    SX_CHECK(missing_hr != 0);
    SX_CHECK(missing_hr != kNotImplemented);

    SX_CHECK_EQ((CallSlot(object, kSetInterface, &kAbiPrivateGuid, interface_object,
                          uintptr_t{0})),
                intptr_t{0});
    void* got = nullptr;
    uint32_t got_size = sizeof(got);
    SX_CHECK_EQ((CallSlot(object, kGet, &kAbiPrivateGuid, &got_size, &got)), intptr_t{0});
    SX_CHECK_EQ(got_size, static_cast<uint32_t>(sizeof(void*)));
    SX_CHECK(got == interface_object);
    if (got) CallSlot(got, kRelease);

    // Zero bytes removes the entry, releasing the interface pointer the host
    // held, so the store is clean for the next check.
    SX_CHECK_EQ((CallSlot(object, kSet, &kAbiPrivateGuid, uintptr_t{0},
                          static_cast<void*>(nullptr))),
                intptr_t{0});
    (void)who;
    return 0;
}

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

void* CreateCommittedBuffer(void* device, D3D12_HEAP_TYPE heap, uint64_t bytes,
                            D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = heap;
    const D3D12_RESOURCE_DESC desc = BufferDesc(bytes);
    void* resource = nullptr;
    const intptr_t hr = CallSlot(device, kDevCreateCommittedResource, &props, uintptr_t{0}, &desc,
                                 static_cast<uintptr_t>(state), static_cast<void*>(nullptr),
                                 static_cast<void*>(nullptr), &resource);
    if (hr != 0) {
        std::cerr << "[test_d3d12_xs_abi] FAILED: CreateCommittedResource -> 0x"
                  << std::hex << static_cast<uint32_t>(hr) << std::dec << "\n";
        return nullptr;
    }
    return resource;
}

// Issue #833: device vtable slot 61 driven through the live COM device proxy
// behind BLACKWALL_CONSOLE_SAMPLER_DECODE: a valid block decodes, an
// out-of-domain and a short block fall back and count, a foreign record is
// refused and with the switch off nothing moves.
int RunComSamplerSlotDecodeLive(void* device) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    heap_desc.NumDescriptors = 4;
    void* sampler_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &heap_desc,
                        static_cast<void*>(nullptr), &sampler_heap)));
    SX_CHECK(sampler_heap != nullptr);
    const uintptr_t record = static_cast<uintptr_t>(CallSlot(sampler_heap, 9));
    SX_CHECK(record != 0);
    uint32_t words[27] = {};
    words[1] = 2u;  // anisotropic magnification
    words[2] = 2u;  // anisotropic minification
    words[3] = 2u;  // linear mips
    words[6] = 1u;  // wrap
    words[7] = 3u;  // clamp
    words[8] = 4u;  // border
    words[13] = 8u;
    const auto slot = [device, record](const void* desc, uintptr_t dst) {
        return CallSlot(device, kDevCreateSamplerX, reinterpret_cast<uintptr_t>(desc), dst,
                        uintptr_t{0});
    };
    // The counters are read through the shim export; the DLL holds its own
    // copy of the coherence counters.
    const auto expect_counters = [](uint64_t decoded, uint64_t fallback) {
        D3D12XBOX_CONSOLE_SAMPLER_SLOT_STATS counters{};
        SX_CHECK_EQ(D3D12XboxGetConsoleSamplerSlotStats(&counters), 0);
        SX_CHECK_EQ(counters.Decoded, decoded);
        SX_CHECK_EQ(counters.Fallback, fallback);
        return 0;
    };
    expect_counters(0, 0);
    const char* previous = std::getenv("BLACKWALL_CONSOLE_SAMPLER_DECODE");
    const std::string saved = previous ? previous : "";
    SX_CHECK_EQ(_putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", "1"), 0);

    SX_CHECK_EQ(slot(words, record), intptr_t{0});  // valid block decodes
    expect_counters(1, 0);
    uint32_t bad[27] = {};
    std::memcpy(bad, words, sizeof(bad));
    bad[6] = 9u;  // address mode outside the console's domain
    SX_CHECK_EQ(slot(bad, record), intptr_t{0});
    expect_counters(1, 1);

    // Only 64 readable bytes before a no-access page: the readable-length check
    // refuses the short block without faulting.
    SYSTEM_INFO system_info{};
    GetSystemInfo(&system_info);
    const size_t page = system_info.dwPageSize != 0 ? system_info.dwPageSize : 4096u;
    void* reserve = VirtualAlloc(nullptr, page * 2u, MEM_RESERVE, PAGE_READWRITE);
    SX_CHECK(reserve != nullptr);
    void* first_page = VirtualAlloc(reserve, page * 2u, MEM_COMMIT, PAGE_READWRITE);
    SX_CHECK(first_page != nullptr);
    DWORD old_protect = 0;
    SX_CHECK(VirtualProtect(static_cast<uint8_t*>(reserve) + page, page, PAGE_NOACCESS,
                            &old_protect) != 0);
    uint32_t* short_block =
        reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(first_page) + page - 64u);
    std::memcpy(short_block, words, 64u);
    SX_CHECK_EQ(slot(short_block, record), intptr_t{0});
    expect_counters(1, 2);
    VirtualFree(reserve, 0, MEM_RELEASE);

    // A record no registered heap owns is still refused, with no counter moved.
    SX_CHECK_EQ(slot(words, uintptr_t{0x12345678u}), intptr_t{0});
    expect_counters(1, 2);
    // With the switch off the slot stages the stand-in and moves no counter.
    SX_CHECK_EQ(_putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", "0"), 0);
    SX_CHECK_EQ(slot(words, record), intptr_t{0});
    expect_counters(1, 2);
    _putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", saved.c_str());
    ReleaseGuest(sampler_heap);
    return 0;
}

// Issue #833: an empty guest root signature (no parameters, no static
// samplers), so the runtime-coverage twin appends its coverage samplers from
// register 0 space 0. Returns null when the host serializer refuses it.
ID3DBlob* SerializeEmptyGuestRootSignature() {
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const int32_t hr = D3D12XsSerializeRootSignature(
        &desc, D3D_ROOT_SIGNATURE_VERSION_1_0, reinterpret_cast<void**>(&blob),
        reinterpret_cast<void**>(&errors));
    if (errors != nullptr) errors->Release();
    if (hr < 0 || blob == nullptr) {
        if (blob != nullptr) blob->Release();
        return nullptr;
    }
    return blob;
}

// The static sampler the runtime coverage carries when the switch is off or no
// console sampler description has been decoded: the linear-wrap stand-in.
int ExpectCoverageStandIn(const D3D12XBOX_RUNTIME_COVERAGE_SAMPLER& s) {
    SX_CHECK_EQ(s.Filter, uint32_t{0x15});  // MIN_MAG_MIP_LINEAR
    SX_CHECK_EQ(s.AddressU, uint32_t{1});   // WRAP
    SX_CHECK_EQ(s.AddressV, uint32_t{1});
    SX_CHECK_EQ(s.AddressW, uint32_t{1});
    SX_CHECK_EQ(s.MaxAnisotropy, uint32_t{1});
    SX_CHECK_EQ(s.ComparisonFunc, uint32_t{1});  // NEVER
    SX_CHECK_EQ(s.BorderColor, uint32_t{1});     // OPAQUE_BLACK
    SX_CHECK_EQ(s.MinLod, 0.0f);
    SX_CHECK(s.MaxLod > 3.0e+38f);
    SX_CHECK_EQ(s.ShaderRegister, uint32_t{0});
    SX_CHECK_EQ(s.RegisterSpace, uint32_t{0});
    SX_CHECK_EQ(s.ShaderVisibility, uint32_t{0});  // ALL
    return 0;
}

// Issue #833: before anything decodes, the runtime-coverage static samplers are
// the linear-wrap stand-in with the switch off and with it armed but no
// remembered description.
int RunConsoleSamplerCoverageStandIn() {
    ID3DBlob* blob = SerializeEmptyGuestRootSignature();
    SX_CHECK(blob != nullptr);
    const char* previous = std::getenv("BLACKWALL_CONSOLE_SAMPLER_DECODE");
    const std::string saved = previous ? previous : "";
    D3D12XBOX_RUNTIME_COVERAGE_SAMPLER samplers[4] = {};
    // The switch off: the stand-in.
    SX_CHECK_EQ(_putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", "0"), 0);
    int32_t count = BlackwallGetRuntimeCoverageStaticSamplers(
        blob->GetBufferPointer(), blob->GetBufferSize(), samplers, 4u);
    SX_CHECK(count > 0);
    if (ExpectCoverageStandIn(samplers[0]) != 0) return 1;
    // The switch armed with nothing decoded yet: still the stand-in.
    SX_CHECK_EQ(_putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", "1"), 0);
    count = BlackwallGetRuntimeCoverageStaticSamplers(
        blob->GetBufferPointer(), blob->GetBufferSize(), samplers, 4u);
    SX_CHECK(count > 0);
    if (ExpectCoverageStandIn(samplers[0]) != 0) return 1;
    _putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", saved.c_str());
    blob->Release();
    return 0;
}

// Issue #833: the runtime-coverage static samplers carry the remembered
// console sampler description while the switch is armed and the stand-in when
// it is off. A distinctive block is decoded through the live sampler-create
// slot so the remembered description comes through the decoder.
int RunConsoleSamplerCoverageLive(void* device) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    heap_desc.NumDescriptors = 2;
    void* sampler_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &heap_desc,
                        static_cast<void*>(nullptr), &sampler_heap)));
    SX_CHECK(sampler_heap != nullptr);
    const uintptr_t record = static_cast<uintptr_t>(CallSlot(sampler_heap, 9));
    SX_CHECK(record != 0);
    uint32_t words[27] = {};
    words[1] = 2u;  // anisotropic magnification
    words[2] = 2u;  // anisotropic minification
    words[3] = 2u;  // linear mips
    words[5] = 0u;  // plain reduction word, comparing via words[16]
    words[6] = 1u;  // wrap
    words[7] = 3u;  // clamp
    words[8] = 4u;  // border
    words[9] = ConsoleFloatBits(0.25f);   // min LOD
    words[10] = ConsoleFloatBits(8.0f);   // max LOD
    words[11] = ConsoleFloatBits(-2.0f);  // mip LOD bias
    words[13] = 32u;                      // clamped to 16
    words[16] = 4u;                       // less-or-equal comparison
    words[17] = ConsoleFloatBits(0.75f);
    words[18] = ConsoleFloatBits(0.625f);
    words[19] = ConsoleFloatBits(0.875f);
    words[20] = ConsoleFloatBits(1.0f);
    ID3DBlob* blob = SerializeEmptyGuestRootSignature();
    SX_CHECK(blob != nullptr);
    const char* previous = std::getenv("BLACKWALL_CONSOLE_SAMPLER_DECODE");
    const std::string saved = previous ? previous : "";
    SX_CHECK_EQ(_putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", "1"), 0);
    SX_CHECK_EQ(CallSlot(device, kDevCreateSamplerX, reinterpret_cast<uintptr_t>(words), record,
                         uintptr_t{0}),
                intptr_t{0});
    D3D12XBOX_RUNTIME_COVERAGE_SAMPLER samplers[4] = {};
    const int32_t count = BlackwallGetRuntimeCoverageStaticSamplers(
        blob->GetBufferPointer(), blob->GetBufferSize(), samplers, 4u);
    SX_CHECK(count > 0);
    const D3D12XBOX_RUNTIME_COVERAGE_SAMPLER& decoded = samplers[0];
    SX_CHECK_EQ(decoded.Filter, uint32_t{0xD5});  // anisotropic, comparison reduction
    SX_CHECK_EQ(decoded.AddressU, uint32_t{1});
    SX_CHECK_EQ(decoded.AddressV, uint32_t{3});
    SX_CHECK_EQ(decoded.AddressW, uint32_t{4});
    SX_CHECK(std::fabs(decoded.MipLodBias - (-2.0f)) < 1e-6f);
    SX_CHECK_EQ(decoded.MaxAnisotropy, uint32_t{16});
    SX_CHECK_EQ(decoded.ComparisonFunc, uint32_t{4});
    SX_CHECK_EQ(decoded.BorderColor, uint32_t{2});  // OPAQUE_WHITE
    SX_CHECK(std::fabs(decoded.MinLod - 0.25f) < 1e-6f);
    SX_CHECK(std::fabs(decoded.MaxLod - 8.0f) < 1e-6f);
    SX_CHECK_EQ(decoded.ShaderRegister, uint32_t{0});
    SX_CHECK_EQ(decoded.RegisterSpace, uint32_t{0});
    // With the switch off the stand-in returns even though a description was
    // remembered.
    SX_CHECK_EQ(_putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", "0"), 0);
    const int32_t off_count = BlackwallGetRuntimeCoverageStaticSamplers(
        blob->GetBufferPointer(), blob->GetBufferSize(), samplers, 4u);
    SX_CHECK(off_count > 0);
    if (ExpectCoverageStandIn(samplers[0]) != 0) return 1;
    _putenv_s("BLACKWALL_CONSOLE_SAMPLER_DECODE", saved.c_str());
    blob->Release();
    ReleaseGuest(sampler_heap);
    return 0;
}

int RunComVtableParity() {
    // The console's own COM proxies are only handed to a run that says it is a
    // title; this section is the run that says so.
    const char* previous = std::getenv("BLACKWALL_REAL_TITLE");
    const std::string saved = previous ? previous : "";
    _putenv_s("BLACKWALL_REAL_TITLE", "1");

    void* device = nullptr;
    ASSERT_OK((CreateParityDevice(0x20001u, &device)));
    SX_CHECK(device != nullptr);

    // A wired slot answers something other than the generic stub, with one
    // documented exception the null probe runs into: the prebuild-info slot
    // reads a zeroed desktop pointer as the console's own call shape and
    // answers E_NOTIMPL for it, so that slot is driven with a real inputs
    // structure and must answer S_OK with sizes a BLAS of one triangle needs.
    SX_CHECK(CallSlot(device, kDevCreatePipelineState, static_cast<void*>(nullptr),
                      static_cast<void*>(nullptr), static_cast<void*>(nullptr)) != kNotImplemented);
    SX_CHECK(CallSlot(device, kDevCreateSamplerX, static_cast<void*>(nullptr),
                      static_cast<void*>(nullptr), static_cast<void*>(nullptr)) != kNotImplemented);
    if (RunComSamplerSlotDecodeLive(device) != 0) return 1;
    if (RunConsoleSamplerCoverageLive(device) != 0) return 1;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS as_inputs{};
    as_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    as_inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
    as_inputs.NumDescs = 1;
    as_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    D3D12_RAYTRACING_GEOMETRY_DESC as_geometry{};
    as_geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    as_geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    as_geometry.Triangles.VertexCount = 3;
    as_geometry.Triangles.VertexBuffer.StrideInBytes = 12;
    as_inputs.pGeometryDescs = &as_geometry;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO as_prebuild{};
    SX_CHECK_EQ((CallSlot(device, kDevGetRaytracingPrebuildInfo, &as_inputs, &as_prebuild,
                          uintptr_t{0})),
                intptr_t{0});
    SX_CHECK(as_prebuild.ResultDataMaxSizeInBytes > 0);
    SX_CHECK(as_prebuild.ScratchDataSizeInBytes > 0);
    // The refusal half: an inputs structure with no geometry behind it is a
    // build the host cannot run, so the slot answers E_INVALIDARG rather than
    // handing it to a hardware compiler that faults the process on it.
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS broken_inputs = as_inputs;
    broken_inputs.pGeometryDescs = nullptr;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO unused_prebuild{};
    SX_CHECK_EQ((CallSlot(device, kDevGetRaytracingPrebuildInfo, &broken_inputs,
                          &unused_prebuild, uintptr_t{0})),
                kInvalidArg);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandQueue, &queue_desc,
                                          static_cast<void*>(nullptr), &queue)));
    void* allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                                          uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                                          static_cast<void*>(nullptr), &allocator)));
    void* list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                                          uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                                          static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                                          &list)));
    void* bundle_allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                                          uintptr_t{D3D12_COMMAND_LIST_TYPE_BUNDLE},
                                          static_cast<void*>(nullptr), &bundle_allocator)));
    void* bundle = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                                          uintptr_t{D3D12_COMMAND_LIST_TYPE_BUNDLE},
                                          bundle_allocator, static_cast<void*>(nullptr),
                                          static_cast<void*>(nullptr), &bundle)));
    void* fence = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                                          static_cast<void*>(nullptr), &fence)));
    D3D12_QUERY_HEAP_DESC query_heap_desc{};
    query_heap_desc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    query_heap_desc.Count = 2;
    void* query_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateQueryHeap, &query_heap_desc,
                                          static_cast<void*>(nullptr), &query_heap)));

    // Issue #844: the IDXGI device, the DMA command list and the pipeline
    // library answer the private-data trio instead of the not-implemented stub,
    // and the two tables that declare SetName forward it.
    void* dxgi_device = nullptr;
    const IID dxgi_device_iid = __uuidof(IDXGIDevice);
    ASSERT_OK((CallSlot(device, kQueryInterface, reinterpret_cast<uintptr_t>(&dxgi_device_iid),
                        reinterpret_cast<uintptr_t>(&dxgi_device))));
    SX_CHECK(dxgi_device != nullptr);
    if (CheckPrivateDataTrio(dxgi_device, device, "IDXGIDevice", true) != 0) return 1;
    ReleaseGuest(dxgi_device);

    void* dma_allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                        &dma_allocator)));
    uint32_t dma_desc[8] = {16u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    void* dma_list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandListX, dma_desc, dma_allocator,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &dma_list)));
    SX_CHECK(dma_list != nullptr);
    if (CheckPrivateDataTrio(dma_list, device, "DMA command list", false) != 0) return 1;
    static const wchar_t kDmaListName[] = L"blackwall-issue-844-dma";
    SX_CHECK_EQ((CallSlot(dma_list, kSlotSetName, kDmaListName, uintptr_t{0}, uintptr_t{0})),
                intptr_t{0});
    ReleaseGuest(dma_list);
    ReleaseGuest(dma_allocator);

    void* library = nullptr;
    const intptr_t library_hr = CallSlot(device, kDevCreatePipelineLibrary, uintptr_t{0},
                                         uintptr_t{0}, &library);
    SX_CHECK(library_hr != kNotImplemented);
    if (library_hr == 0 && library != nullptr) {
        if (CheckPrivateDataTrio(library, device, "pipeline library", false) != 0) return 1;
        static const wchar_t kLibraryName[] = L"blackwall-issue-844-library";
        SX_CHECK_EQ((CallSlot(library, kSlotSetName, kLibraryName, uintptr_t{0}, uintptr_t{0})),
                    intptr_t{0});
        ReleaseGuest(library);
    }

    void* buffer = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT, 4096,
                                         D3D12_RESOURCE_STATE_COMMON);

    // The resource slots the console reaches past the shared prefix.
    D3D12_HEAP_PROPERTIES heap_props{};
    D3D12_HEAP_FLAGS heap_flags = D3D12_HEAP_FLAG_NONE;
    ASSERT_OK((CallSlot(buffer, kResGetHeapProperties, &heap_props, &heap_flags,
                                          uintptr_t{0})));
    SX_CHECK_EQ(heap_props.Type, D3D12_HEAP_TYPE_DEFAULT);

    // A DEFAULT-heap buffer has no CPU-side subresource write, so the host
    // refuses it: the point is that the call reaches the host at all rather
    // than the E_NOTIMPL stub.
    SX_CHECK(CallSlot(buffer, kResWriteToSubresource, uintptr_t{0}, static_cast<void*>(nullptr),
                      static_cast<void*>(nullptr), uintptr_t{0}, uintptr_t{0}) != kNotImplemented);
    SX_CHECK(CallSlot(buffer, kResReadFromSubresource, static_cast<void*>(nullptr), uintptr_t{0},
                      uintptr_t{0}, uintptr_t{0}, static_cast<void*>(nullptr)) != kNotImplemented);

    // GetResourceTiling on a buffer reports the buffer's own tile count.
    UINT total_tiles = 0;
    D3D12_PACKED_MIP_INFO packed{};
    D3D12_TILE_SHAPE shape{};
    UINT num_tilings = 0;
    ASSERT_OK((CallSlot(device, kDevGetResourceTiling, buffer, &total_tiles,
                                          &packed, &shape, &num_tilings, uintptr_t{0},
                                          static_cast<void*>(nullptr), uintptr_t{0})));

    // The versioned committed-resource slots create the same proxy a title then
    // releases like any other resource.
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    const D3D12_RESOURCE_DESC desc1 = BufferDesc(2048);
    void* versioned = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommittedResource1, &props, uintptr_t{0},
                                          &desc1, uintptr_t{D3D12_RESOURCE_STATE_COMMON},
                                          static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                                          static_cast<void*>(nullptr), &versioned)));
    SX_CHECK(versioned != nullptr);

    D3D12_RESOURCE_DESC1 desc2{};
    desc2.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc2.Width = 2048;
    desc2.Height = 1;
    desc2.DepthOrArraySize = 1;
    desc2.MipLevels = 1;
    desc2.Format = DXGI_FORMAT_UNKNOWN;
    desc2.SampleDesc.Count = 1;
    desc2.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_RESOURCE_ALLOCATION_INFO1 info1{};
    using AllocationInfo2Fn = D3D12_RESOURCE_ALLOCATION_INFO (*)(void*, UINT, UINT,
                                                               const D3D12_RESOURCE_DESC1*,
                                                               D3D12_RESOURCE_ALLOCATION_INFO1*);
    void** device_vtable = *reinterpret_cast<void***>(device);
    auto allocation_info2 = reinterpret_cast<AllocationInfo2Fn>(
        device_vtable[kDevGetResourceAllocationInfo2]);
    UINT num_descs1 = 1;
    const D3D12_RESOURCE_ALLOCATION_INFO alloc2 = allocation_info2(device, 0, num_descs1, &desc2,
                                                                  &info1);
    SX_CHECK(alloc2.SizeInBytes > 0);

    void* versioned2 = nullptr;
    const intptr_t committed2 = CallSlot(device, kDevCreateCommittedResource2, &props, uintptr_t{0},
                                         &desc2, uintptr_t{D3D12_RESOURCE_STATE_COMMON},
                                         static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                                         static_cast<void*>(nullptr), &versioned2);
    SX_CHECK(committed2 == 0 || committed2 == kNotImplemented);

    // A placed resource needs a heap of its own.
    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = 65536;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Alignment = 65536;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    void* heap = nullptr;
    const intptr_t heap_hr = CallSlot(device, kDevCreateHeap, &heap_desc,
                                      static_cast<void*>(nullptr), &heap);
    if (heap_hr == 0 && heap != nullptr) {
        void* placed = nullptr;
        const intptr_t placed_hr = CallSlot(device, kDevCreatePlacedResource1, heap, uintptr_t{0},
                                            &desc2, uintptr_t{D3D12_RESOURCE_STATE_COMMON},
                                            static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                                            &placed);
        SX_CHECK(placed_hr == 0 || placed_hr == kNotImplemented);
        if (placed != nullptr) ReleaseGuest(placed);
        ReleaseGuest(heap);
    }

    // The device's SuspendX/ResumeX pair.
    ASSERT_OK((CallSlot(device, kDevSuspendX, uintptr_t{0}, uintptr_t{0},
                                          uintptr_t{0})));
    ASSERT_OK((CallSlot(device, kDevResumeX, uintptr_t{0}, uintptr_t{0},
                                          uintptr_t{0})));

    // A render target for the render-pass case: a render pass is the host's
    // own, so the pass needs one real target and one real view.
    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = 16;
    target_desc.Height = 16;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target_desc.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES target_heap{};
    target_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    void* target = nullptr;
    // Issue #1194: a successful creation never reaches the latch helper, so the
    // failed-creation counter the [STATS] line carries stays where it was.
    const uint64_t create_failures_before = D3D12XboxGetResourceCreateFailureCount();
    ASSERT_OK((CallSlot(device, kDevCreateCommittedResource, &target_heap, uintptr_t{0},
                        &target_desc, uintptr_t{D3D12_RESOURCE_STATE_RENDER_TARGET},
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &target)));
    SX_CHECK_EQ(D3D12XboxGetResourceCreateFailureCount(), create_failures_before);
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &rtv_heap_desc,
                        static_cast<void*>(nullptr), &rtv_heap)));
    const uintptr_t rtv = static_cast<uintptr_t>(CallSlot(rtv_heap, 9));
    ASSERT_OK((CallSlot(device, kDevCreateRenderTargetView, target, static_cast<void*>(nullptr),
                        rtv)));

    // The command-list slots a title records before the close. Only the paths
    // the whole adapter supports live here; the feature-dependent ones are on
    // the probe list below, because a call a device does not support marks the
    // list and would make the close fail for the wrong reason.
    ASSERT_OK((CallSlot(list, kListSetPredication, static_cast<void*>(nullptr),
                        uintptr_t{0}, uintptr_t{0})));
    using DepthBoundsFn = intptr_t (*)(void*, float, float, uintptr_t);
    auto depth_bounds = reinterpret_cast<DepthBoundsFn>(
        reinterpret_cast<void**>(*reinterpret_cast<void***>(list))[kListOMSetDepthBounds]);
    ASSERT_OK((depth_bounds(list, 0.0f, 1.0f, uintptr_t{0})));

    D3D12_RENDER_PASS_RENDER_TARGET_DESC rt_pass{};
    rt_pass.cpuDescriptor.ptr = static_cast<SIZE_T>(rtv);
    rt_pass.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
    rt_pass.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_pass.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    ASSERT_OK((CallSlot(list, kListBeginRenderPass, uintptr_t{1}, &rt_pass,
                        static_cast<void*>(nullptr), uintptr_t{0})));
    ASSERT_OK((CallSlot(list, kListEndRenderPass, uintptr_t{0}, uintptr_t{0}, uintptr_t{0})));

    ASSERT_OK((CallSlot(list, kListBeginQuery, query_heap,
                        uintptr_t{D3D12_QUERY_TYPE_OCCLUSION}, uintptr_t{0}, uintptr_t{0})));
    ASSERT_OK((CallSlot(list, kListEndQuery, query_heap,
                        uintptr_t{D3D12_QUERY_TYPE_OCCLUSION}, uintptr_t{0}, uintptr_t{0})));
    void* query_readback = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK, 256,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    ASSERT_OK((CallSlot(list, kListResolveQueryData, query_heap,
                        uintptr_t{D3D12_QUERY_TYPE_OCCLUSION}, uintptr_t{0}, uintptr_t{2},
                        query_readback, uintptr_t{0})));

    ASSERT_OK((CallSlot(bundle, kListClose)));
    ASSERT_OK((CallSlot(list, kListExecuteBundle, bundle, uintptr_t{0}, uintptr_t{0})));

    // DiscardResource is a hint the host may ignore; it must not be a stub.
    ASSERT_OK((CallSlot(list, kListDiscardResource, target, static_cast<void*>(nullptr),
                        uintptr_t{0})));

    // The console's GPU WaitForValue is recorded on the list and its split is
    // honoured by the queue; recording it must succeed.
    ASSERT_OK((CallSlot(list, kListWaitForValue, uintptr_t{0}, uintptr_t{0}, uintptr_t{0})));

    ASSERT_OK((CallSlot(list, kListClose)));
    void* lists[] = {list};
    ASSERT_OK((CallSlot(queue, kQueueExecuteCommandLists, uintptr_t{1}, lists,
                                          uintptr_t{0})));
    ASSERT_OK((CallSlot(queue, kQueueSignal, fence, uintptr_t{1}, uintptr_t{0})));
    // Let the software adapter finish the submission before the probe lists and
    // the V4 device are made, so teardown never races a worker still running it.
    int main_fence_spins = 0;
    while (static_cast<uint64_t>(CallSlot(fence, kFenceGetCompletedValue)) < 1u &&
           main_fence_spins < 20000) {
        Sleep(1);
        ++main_fence_spins;
    }
    SX_CHECK(main_fence_spins < 20000);
    UINT64 frequency = 0;
    UINT64 gpu_clock = 0;
    UINT64 cpu_clock = 0;
    // A software adapter may answer no timestamp at all; what matters is that
    // the slot reaches the host's queue rather than the E_NOTIMPL stub.
    SX_CHECK(CallSlot(queue, kQueueGetTimestampFrequency, &frequency, uintptr_t{0},
                      uintptr_t{0}) != kNotImplemented);
    // The calibration pair is the host's own answer; a software adapter may
    // report no calibration, so the slot is driven and its answer accepted.
    (void)CallSlot(queue, kQueueGetClockCalibration, &gpu_clock, &cpu_clock, uintptr_t{0});

    // The feature-dependent slots are asked of the adapter, not assumed: a host
    // without mesh shaders, shading-rate or enhanced barriers records an error
    // on the list, so they are driven on a probe list that is released without
    // a close and the main submission above keeps its clean state.
    void* probe_allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                        &probe_allocator)));
    void* probe_list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, probe_allocator,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &probe_list)));
    SX_CHECK(CallSlot(probe_list, kListResolveSubresourceRegion, static_cast<void*>(nullptr),
                      uintptr_t{0}, uintptr_t{0}, uintptr_t{0}, static_cast<void*>(nullptr),
                      uintptr_t{0}, static_cast<void*>(nullptr), uintptr_t{0},
                      uintptr_t{D3D12_RESOLVE_MODE_DECOMPRESS}) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListBuildRaytracingAs, static_cast<void*>(nullptr), uintptr_t{0},
                      static_cast<void*>(nullptr)) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListDispatchRays, static_cast<void*>(nullptr), uintptr_t{0},
                      uintptr_t{0}) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListClearUavUint, uintptr_t{0}, uintptr_t{0}, buffer,
                      static_cast<void*>(nullptr), uintptr_t{0},
                      static_cast<void*>(nullptr)) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListClearUavFloat, uintptr_t{0}, uintptr_t{0}, buffer,
                      static_cast<void*>(nullptr), uintptr_t{0},
                      static_cast<void*>(nullptr)) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListCopyRaytracingAs, uintptr_t{0}, uintptr_t{0}, uintptr_t{0},
                      uintptr_t{0}) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListEmitPostbuildInfo, static_cast<void*>(nullptr), uintptr_t{0},
                      static_cast<void*>(nullptr)) != kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListSetPipelineState1, static_cast<void*>(nullptr), uintptr_t{0},
                      uintptr_t{0}) != kNotImplemented);
    const intptr_t mesh_hr = CallSlot(probe_list, kListDispatchMesh, uintptr_t{1}, uintptr_t{1},
                                      uintptr_t{1}, uintptr_t{0});
    // The mesh slot's contract is the device's own answer about mesh shaders,
    // asked of the device before the expectation is set: a device that reports
    // the feature has the slot wired, so it records the dispatch (S_OK) or
    // refuses the probe's dispatch, which binds no pipeline state first
    // (E_INVALIDARG), and never answers the generic E_NOTIMPL stub. A device
    // without the feature gets the documented E_NOTIMPL refusal. Anything else
    // is a broken slot table and fails here.
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 mesh_caps{};
    const intptr_t mesh_caps_hr =
        CallSlot(device, kDevCheckFeatureSupport, uintptr_t{D3D12_FEATURE_D3D12_OPTIONS7},
                 &mesh_caps, uintptr_t{sizeof(mesh_caps)});
    SX_CHECK_EQ(mesh_caps_hr, intptr_t{0});
    if (mesh_caps.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
        SX_CHECK(mesh_hr == 0 || mesh_hr == kInvalidArg);
    } else {
        SX_CHECK(mesh_hr == kNotImplemented || mesh_hr == kInvalidArg);
    }
    const intptr_t shading_hr = CallSlot(probe_list, kListRSSetShadingRate,
                                         uintptr_t{D3D12_SHADING_RATE_1X1},
                                         static_cast<void*>(nullptr), uintptr_t{0});
    SX_CHECK(shading_hr == 0 || shading_hr == kNotImplemented);
    SX_CHECK(CallSlot(probe_list, kListRSSetShadingRateImage, static_cast<void*>(nullptr),
                      uintptr_t{0}, uintptr_t{0}) != kNotImplemented);
    D3D12_BUFFER_BARRIER buffer_barrier{};
    buffer_barrier.pResource = static_cast<ID3D12Resource*>(buffer);
    buffer_barrier.SyncBefore = D3D12_BARRIER_SYNC_ALL;
    buffer_barrier.SyncAfter = D3D12_BARRIER_SYNC_ALL;
    buffer_barrier.AccessBefore = D3D12_BARRIER_ACCESS_COMMON;
    buffer_barrier.AccessAfter = D3D12_BARRIER_ACCESS_COMMON;
    D3D12_BARRIER_GROUP barrier_group{};
    barrier_group.Type = D3D12_BARRIER_TYPE_BUFFER;
    barrier_group.NumBarriers = 1;
    barrier_group.pBufferBarriers = &buffer_barrier;
    const intptr_t barrier_hr = CallSlot(probe_list, kListEnhancedBarrier, uintptr_t{1},
                                         &barrier_group, uintptr_t{0});
    SX_CHECK(barrier_hr == 0 || barrier_hr == kNotImplemented);
    ReleaseGuest(probe_list);
    ReleaseGuest(probe_allocator);

    // ---------------------------------------------------------------------
    // The later SDK's queue: two extra methods ahead of Signal shift the
    // shared pair and the timestamp group two slots on. The V4 table must
    // answer them, and its command list must answer DispatchMesh at its own
    // shifted position.
    // ---------------------------------------------------------------------
    void* device_v4 = nullptr;
    ASSERT_OK((CreateParityDevice(0x20004u, &device_v4)));
    D3D12_COMMAND_QUEUE_DESC queue_desc_v4{};
    queue_desc_v4.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue_v4 = nullptr;
    ASSERT_OK((CallSlot(device_v4, kDevCreateCommandQueue, &queue_desc_v4,
                        static_cast<void*>(nullptr), &queue_v4)));
    void* fence_v4 = nullptr;
    ASSERT_OK((CallSlot(device_v4, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                        static_cast<void*>(nullptr), &fence_v4)));
    void* allocator_v4 = nullptr;
    ASSERT_OK((CallSlot(device_v4, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, static_cast<void*>(nullptr),
                        &allocator_v4)));
    void* list_v4 = nullptr;
    ASSERT_OK((CallSlot(device_v4, kDevCreateCommandList, uintptr_t{0},
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator_v4,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list_v4)));
    UINT64 frequency_v4 = 0;
    SX_CHECK(CallSlot(queue_v4, kQueueV4GetTimestampFrequency, &frequency_v4, uintptr_t{0},
                      uintptr_t{0}) != kNotImplemented);
    UINT64 gpu_clock_v4 = 0;
    UINT64 cpu_clock_v4 = 0;
    (void)CallSlot(queue_v4, kQueueV4GetClockCalibration, &gpu_clock_v4, &cpu_clock_v4,
                   uintptr_t{0});
    D3D12_COMMAND_QUEUE_DESC desc_out{};
    CallSlot(queue_v4, kQueueV4GetDesc, &desc_out, uintptr_t{0}, uintptr_t{0});
    SX_CHECK_EQ(desc_out.Type, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ASSERT_OK((CallSlot(queue_v4, kQueueV4Wait, fence_v4, uintptr_t{0}, uintptr_t{0})));
    ASSERT_OK((CallSlot(queue_v4, kQueueV4Signal, fence_v4, uintptr_t{1}, uintptr_t{0})));
    const intptr_t mesh_v4 = CallSlot(list_v4, kListV4DispatchMesh, uintptr_t{1}, uintptr_t{1},
                                      uintptr_t{1}, uintptr_t{0});
    // The V4 slot is the same handler at its shifted position, so it owes the
    // same answers the device's reported caps set above.
    if (mesh_caps.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
        SX_CHECK(mesh_v4 == 0 || mesh_v4 == kInvalidArg);
    } else {
        SX_CHECK(mesh_v4 == kNotImplemented || mesh_v4 == kInvalidArg);
    }
    ReleaseGuest(list_v4);
    ReleaseGuest(allocator_v4);
    ReleaseGuest(fence_v4);
    ReleaseGuest(queue_v4);
    ReleaseGuest(device_v4);

    ReleaseGuest(rtv_heap);
    ReleaseGuest(target);
    ReleaseGuest(query_readback);
    ReleaseGuest(buffer);
    ReleaseGuest(query_heap);
    ReleaseGuest(fence);
    ReleaseGuest(bundle);
    ReleaseGuest(bundle_allocator);
    ReleaseGuest(list);
    ReleaseGuest(allocator);
    ReleaseGuest(queue);
    ReleaseGuest(device);

    _putenv_s("BLACKWALL_REAL_TITLE", saved.c_str());
    return 0;
}

// ---------------------------------------------------------------------------
// F43: the out-of-line command-list header
// ---------------------------------------------------------------------------
// A console command list writes a recorded command into its own packet buffer
// while that buffer has room, and calls the interface method's vtable slot when
// it does not. A proxy that reported room would take the commands a title
// records into bytes it does not own, and the method the run implements would
// never be called. The header contract in `d3d12x_out_of_line.h` is the answer:
// the device says commands are out of line, and the list's cursor has reached
// its end pointer.
//
// Two halves below. The first checks the layout and the predicate with no
// device. The second reads the live proxies a title is handed, records a command
// on one of them, and proves the command reached the host: a clear is the
// cheapest command whose effect can be read back byte for byte, and the header
// bytes are unchanged afterwards, which is what out of line means.
namespace ool = blackwall::gpu::d3d12x;

constexpr int kF43Width = 64;
constexpr int kF43Height = 64;
constexpr int kF43ListClose = 9;
constexpr int kF43ListCopyTextureRegion = 16;
constexpr int kF43ListResourceBarrier = 26;
constexpr int kF43ListClearRenderTargetView = 52;
constexpr int kF43ResMap = 8;
constexpr int kF43ResUnmap = 9;
constexpr int kF43HeapCpuStart = 9;
constexpr int kF43QueueExecuteCommandLists = 10;
constexpr int kF43QueueSignal = 14;
constexpr int kF43FenceGetCompletedValue = 8;

int CheckOutOfLineHeaderContract() {
    // The mirror structs the header publishes agree with the offsets it names, so
    // a reader of one is a reader of the other.
    SX_CHECK_EQ(offsetof(ool::DeviceProxyHeader, lpVtbl), size_t{ool::kProxyVtableOffset});
    SX_CHECK_EQ(offsetof(ool::DeviceProxyHeader, ref_count), size_t{ool::kDeviceRefCountOffset});
    SX_CHECK_EQ(offsetof(ool::DeviceProxyHeader, sdk_version),
                size_t{ool::kDeviceSdkVersionOffset});
    SX_CHECK_EQ(offsetof(ool::DeviceProxyHeader, out_of_line),
                size_t{ool::kDeviceOutOfLineOffset});
    SX_CHECK_EQ(offsetof(ool::CommandListProxyHeader, lpVtbl),
                size_t{ool::kProxyVtableOffset});
    SX_CHECK_EQ(offsetof(ool::CommandListProxyHeader, put), size_t{ool::kCmdListPutOffset});
    SX_CHECK_EQ(offsetof(ool::CommandListProxyHeader, limit), size_t{ool::kCmdListLimitOffset});
    // The two pointers sit in the packet buffer, not past its end.
    SX_CHECK(ool::kCmdListPutOffset >= ool::kCmdListInlineFirst);
    SX_CHECK(ool::kCmdListLimitOffset + sizeof(void*) <= ool::kCmdListInlineEnd);

    uint8_t buffer[64] = {};
    // A device that says commands are out of line closes the path on its own.
    SX_CHECK(!ool::InlinePacketAllowed(true, buffer, buffer + sizeof(buffer)));
    // So does a list whose cursor names no buffer, or one that reached the end.
    SX_CHECK(!ool::InlinePacketAllowed(false, nullptr, buffer + sizeof(buffer)));
    SX_CHECK(!ool::InlinePacketAllowed(false, buffer, nullptr));
    SX_CHECK(!ool::InlinePacketAllowed(false, buffer + 8, buffer + 8));
    // The only state that opens it is a flag that is off beside real room.
    SX_CHECK(ool::InlinePacketAllowed(false, buffer, buffer + sizeof(buffer)));

    // The header every proxy of this tree installs is the closed one, and the
    // predicate applied to it is what forces the vtable path.
    SX_CHECK(ool::kOutOfLineHeaderState.out_of_line);
    SX_CHECK(ool::kOutOfLineHeaderState.put == nullptr);
    SX_CHECK(ool::kOutOfLineHeaderState.limit == nullptr);
    SX_CHECK(ool::OutOfLineHeaderForcesVtable(ool::kOutOfLineHeaderState.out_of_line,
                                              ool::kOutOfLineHeaderState.put,
                                              ool::kOutOfLineHeaderState.limit));
    return 0;
}

// A field of a proxy header, read the way a caller that only knows the offsets
// reads it: from the object's own bytes at the offset the contract names. The
// mirror structs above are offsets only, so nothing here depends on the two
// types being the same type.
template <typename T>
T ReadHeaderField(const void* object, std::size_t offset) {
    T value{};
    std::memcpy(&value, static_cast<const uint8_t*>(object) + offset, sizeof(T));
    return value;
}

// The bytes of the list's packet buffer, as a title's inline path would see it.
std::vector<uint8_t> ReadInlineHeader(const void* list) {
    const auto* bytes = static_cast<const uint8_t*>(list);
    return std::vector<uint8_t>(bytes + ool::kCmdListInlineFirst, bytes + ool::kCmdListInlineEnd);
}

int RunOutOfLineHeaderLive() {
    // The console's own COM proxies are only handed to a run that says it is a
    // title, which is the same switch the parity section above turns on.
    const char* previous = std::getenv("BLACKWALL_REAL_TITLE");
    const std::string saved = previous ? previous : "";
    _putenv_s("BLACKWALL_REAL_TITLE", "1");

    void* device = nullptr;
    ASSERT_OK((CreateParityDevice(0x20001u, &device)));

    // The device the title is handed says its commands are recorded out of line.
    const uint8_t out_of_line =
        ReadHeaderField<uint8_t>(device, ool::kDeviceOutOfLineOffset);
    const uint32_t sdk_version =
        ReadHeaderField<uint32_t>(device, ool::kDeviceSdkVersionOffset);
    SX_CHECK_EQ(out_of_line, uint8_t{1});
    SX_CHECK_EQ(sdk_version, uint32_t{0x20001u});

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandQueue, &queue_desc,
                        static_cast<void*>(nullptr), &queue)));
    void* allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                        static_cast<void*>(nullptr), &allocator)));
    void* list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list)));

    // The list's cursor has reached its end pointer: two values that are equal
    // and name no buffer. That is the console's spelling of "no room", and the
    // device flag says the same thing from the other side.
    const auto* put = ReadHeaderField<const uint8_t*>(list, ool::kCmdListPutOffset);
    const auto* limit = ReadHeaderField<const uint8_t*>(list, ool::kCmdListLimitOffset);
    SX_CHECK(put == nullptr);
    SX_CHECK(limit == nullptr);
    SX_CHECK_EQ(reinterpret_cast<std::uintptr_t>(put), reinterpret_cast<std::uintptr_t>(limit));
    SX_CHECK(!ool::InlinePacketAllowed(out_of_line, put, limit));
    SX_CHECK(ool::OutOfLineHeaderForcesVtable(out_of_line, put, limit));

    // Nothing has been written into the packet buffer yet.
    const std::vector<uint8_t> untouched = ReadInlineHeader(list);
    SX_CHECK_EQ(untouched.size(),
                size_t{ool::kCmdListInlineEnd - ool::kCmdListInlineFirst});
    SX_CHECK(std::all_of(untouched.begin(), untouched.end(),
                         [](uint8_t byte) { return byte == 0; }));

    // A target the clear can be read back from.
    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = kF43Width;
    target_desc.Height = kF43Height;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target_desc.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES target_props{};
    target_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    void* target = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommittedResource, &target_props, uintptr_t{0},
                        &target_desc, uintptr_t{D3D12_RESOURCE_STATE_RENDER_TARGET},
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &target)));
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &rtv_heap_desc,
                        static_cast<void*>(nullptr), &rtv_heap)));
    const uintptr_t rtv = static_cast<uintptr_t>(CallSlot(rtv_heap, kF43HeapCpuStart));
    ASSERT_OK((CallSlot(device, kDevCreateRenderTargetView, target, static_cast<void*>(nullptr),
                        rtv)));

    // The method is declared `void` on the interface, so its slot has no answer to
    // check; what it did is read back below.
    const float clear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    CallSlot(list, kF43ListClearRenderTargetView, rtv, clear, uintptr_t{0},
             static_cast<void*>(nullptr));

    // The command was recorded through the COM method. Had it been written into
    // the list's own packet buffer, its bytes would carry it now; they do not,
    // and neither pointer moved.
    const std::vector<uint8_t> recorded = ReadInlineHeader(list);
    SX_CHECK(recorded == untouched);
    SX_CHECK(ReadHeaderField<const uint8_t*>(list, ool::kCmdListPutOffset) == nullptr);
    SX_CHECK(ReadHeaderField<const uint8_t*>(list, ool::kCmdListLimitOffset) == nullptr);

    const uint64_t readback_bytes = static_cast<uint64_t>(kF43Width) * kF43Height * 4u;
    void* readback = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK, readback_bytes,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
    SX_CHECK(readback != nullptr);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = static_cast<ID3D12Resource*>(target);
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ASSERT_OK((CallSlot(list, kF43ListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0})));

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = static_cast<ID3D12Resource*>(readback);
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = kF43Width;
    dst.PlacedFootprint.Footprint.Height = kF43Height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kF43Width * 4u;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = static_cast<ID3D12Resource*>(target);
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    ASSERT_OK((CallSlot(list, kF43ListCopyTextureRegion, &dst, uintptr_t{0}, uintptr_t{0},
                        uintptr_t{0}, &src, static_cast<void*>(nullptr))));

    ASSERT_OK((CallSlot(list, kF43ListClose)));
    void* lists[] = {list};
    ASSERT_OK((CallSlot(queue, kF43QueueExecuteCommandLists, uintptr_t{1}, lists,
                        uintptr_t{0})));
    void* fence = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                        static_cast<void*>(nullptr), &fence)));
    ASSERT_OK((CallSlot(queue, kF43QueueSignal, fence, uintptr_t{1}, uintptr_t{0})));
    int spins = 0;
    while (static_cast<uint64_t>(CallSlot(fence, kF43FenceGetCompletedValue)) < 1u &&
           spins < 20000) {
        Sleep(1);
        ++spins;
    }
    SX_CHECK(spins < 20000);

    void* mapped = nullptr;
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
    ASSERT_OK((CallSlot(readback, kF43ResMap, uintptr_t{0}, &read_range, &mapped)));
    SX_CHECK(mapped != nullptr);
    const auto* pixels = static_cast<const uint8_t*>(mapped);
    const size_t centre = ((size_t{kF43Height} / 2) * kF43Width + kF43Width / 2) * 4;
    // A quarter, a half and three quarters, as the host rounds them.
    SX_CHECK(std::abs(static_cast<int>(pixels[centre + 0]) - 64) <= 2);
    SX_CHECK(std::abs(static_cast<int>(pixels[centre + 1]) - 128) <= 2);
    SX_CHECK(std::abs(static_cast<int>(pixels[centre + 2]) - 191) <= 2);
    SX_CHECK_EQ(pixels[centre + 3], uint8_t{255});
    D3D12_RANGE no_write{0, 0};
    ASSERT_OK((CallSlot(readback, kF43ResUnmap, uintptr_t{0}, &no_write)));

    ReleaseGuest(readback);
    ReleaseGuest(rtv_heap);
    ReleaseGuest(target);
    ReleaseGuest(fence);
    ReleaseGuest(list);
    ReleaseGuest(allocator);
    ReleaseGuest(queue);
    ReleaseGuest(device);

    _putenv_s("BLACKWALL_REAL_TITLE", saved.c_str());
    std::cout << "[test_d3d12_xs_abi] F43: the device says out of line, the list's put "
                 "pointer sits at its limit, and the clear it recorded reached the "
                 "host with the packet buffer untouched\n";
    return 0;
}

// Issue #846: the command-allocator fallback split. A proxy with no host adapter
// keeps the inert allocator and S_OK; a present host device that refuses the
// allocator returns its failure code with a null out pointer, records the refusal
// with its code on the device's removal ring and the shim result ring, and the
// two outcomes are counted apart from each other and from a created allocator.
int RunCommandAllocatorFallbackProbe() {
    // The two outcome counts and their text on the shim's [STATS] line, read
    // from the same formatter the line uses.
    char stats_field[96] = {};
    FormatCommandAllocatorStatsFields(stats_field, sizeof(stats_field), 2, 3);
    SX_CHECK_EQ(std::string(stats_field),
                std::string("cmdalloc_null_device=2 cmdalloc_host_refused=3 "));

    D3D12XboxResetCommandAllocatorStats();
    D3D12XBOX_COMMAND_ALLOCATOR_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetCommandAllocatorStats(&stats), 0);
    SX_CHECK_EQ(stats.Created, uint64_t{0});
    SX_CHECK_EQ(stats.NullDeviceFallbacks, uint64_t{0});
    SX_CHECK_EQ(stats.HostRefusals, uint64_t{0});
    SX_CHECK_EQ(stats.LastRefusalCode, int32_t{0});
    SX_CHECK_EQ(D3D12XboxGetCommandAllocatorStats(nullptr), -1);

    const IID allocator_iid = __uuidof(ID3D12CommandAllocator);

    // The null-device case: no host adapter behind the proxy.
    void* null_device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateNullHostGuestDevice(&null_device), 0);
    SX_CHECK(null_device != nullptr);
    SX_CHECK_EQ(D3D12XboxCreateNullHostGuestDevice(nullptr), -1);
    void* inert = nullptr;
    SX_CHECK_EQ((CallSlot(null_device, kDevCreateCommandAllocator,
                          uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                          reinterpret_cast<uintptr_t>(&allocator_iid),
                          reinterpret_cast<uintptr_t>(&inert))),
                intptr_t{0});
    SX_CHECK(inert != nullptr);
    // The inert allocator answers its S_OK-shaped calls and refuses the rest.
    SX_CHECK_EQ((CallSlot(inert, 8, uintptr_t{0}, uintptr_t{0}, uintptr_t{0})), intptr_t{0});
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(inert, 7, uintptr_t{0}, uintptr_t{0}, uintptr_t{0})),
                static_cast<int32_t>(0x80004001u));
    SX_CHECK_EQ(D3D12XboxGetCommandAllocatorStats(&stats), 0);
    SX_CHECK_EQ(stats.Created, uint64_t{0});
    SX_CHECK_EQ(stats.NullDeviceFallbacks, uint64_t{1});
    SX_CHECK_EQ(stats.HostRefusals, uint64_t{0});
    SX_CHECK_EQ(stats.LastRefusalCode, int32_t{0});
    ReleaseGuest(inert);
    ReleaseGuest(null_device);

    // The host cases run on isolated WARP devices of this test's own; the
    // refusal half removes its device on purpose, so the host answers the
    // allocator request with the removal code. The environment override is set
    // aside for the creations only and put back exactly as it was.
    std::string saved_warp;
    const char* existing_warp = std::getenv("BLACKWALL_PREFER_WARP");
    const bool had_warp = existing_warp != nullptr;
    if (had_warp) {
        saved_warp = existing_warp;
        _putenv_s("BLACKWALL_PREFER_WARP", "");
    }
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.PreferWarp = 1;
    uint64_t removed_device = 0;
    const bool made_removed = D3D12XboxCreateSyntheticDevice(&params, &removed_device) == 0;
    SX_CHECK(made_removed);
    SX_CHECK(removed_device != 0);
    void* guest = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(removed_device, &guest), 0);
    SX_CHECK(guest != nullptr);

    D3D12XboxResetCommandAllocatorStats();
    blackwall::AvTraceSetArmedForTest(true);
    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(removed_device, &native), 0);
    SX_CHECK(native != nullptr);
    auto* host_device = static_cast<ID3D12Device*>(native);
    ID3D12Device5* device5 = nullptr;
    SX_CHECK(SUCCEEDED(host_device->QueryInterface(IID_PPV_ARGS(&device5))) && device5 != nullptr);
    device5->RemoveDevice();
    device5->Release();
    host_device->Release();

    void* refused = reinterpret_cast<void*>(static_cast<uintptr_t>(1));
    const intptr_t refusal = CallSlot(guest, kDevCreateCommandAllocator,
                                      uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                                      reinterpret_cast<uintptr_t>(&allocator_iid),
                                      reinterpret_cast<uintptr_t>(&refused));
    SX_CHECK_EQ(static_cast<uint32_t>(static_cast<int32_t>(refusal)), 0x887A0005u);
    SX_CHECK(refused == nullptr);
    SX_CHECK_EQ(D3D12XboxGetCommandAllocatorStats(&stats), 0);
    SX_CHECK_EQ(stats.Created, uint64_t{0});
    SX_CHECK_EQ(stats.NullDeviceFallbacks, uint64_t{0});
    SX_CHECK_EQ(stats.HostRefusals, uint64_t{1});
    SX_CHECK_EQ(stats.LastRefusalCode, static_cast<int32_t>(0x887A0005u));

    // The refusal is recorded with its code in the shim result ring...
    const std::string trace = blackwall::AvTraceSnapshot();
    SX_CHECK(trace.find("api=CreateCommandAllocator") != std::string::npos);
    SX_CHECK(trace.find("detail=host refused") != std::string::npos);
    SX_CHECK(trace.find("result=0x887A0005") != std::string::npos);
    blackwall::AvTraceSetArmedForTest(false);
    // ...and on the device's removal ring, carrying the list type and the code.
    D3D12XBOX_COMMAND_BREADCRUMB crumbs[D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY] = {};
    uint32_t crumb_count = 0;
    SX_CHECK_EQ(D3D12XboxGetCommandBreadcrumbs(removed_device, crumbs,
                                               D3D12XBOX_COMMAND_BREADCRUMB_CAPACITY,
                                               &crumb_count),
                0);
    SX_CHECK(crumb_count >= 1);
    SX_CHECK_EQ(crumbs[crumb_count - 1].Kind,
                uint32_t{D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED});
    SX_CHECK_EQ(crumbs[crumb_count - 1].ArgumentCount,
                uint32_t{D3D12_COMMAND_LIST_TYPE_DIRECT});
    SX_CHECK_EQ(crumbs[crumb_count - 1].Reserved, uint32_t{0x887A0005u});
    D3D12XBOX_TDR_DIAGNOSTICS diagnostics{};
    SX_CHECK_EQ(D3D12XboxGetTdrDiagnostics(removed_device, &diagnostics), 0);
    SX_CHECK_EQ(diagnostics.DeviceRemoved, uint32_t{1});
    SX_CHECK_EQ(diagnostics.DeviceRemovedReason, static_cast<int32_t>(0x887A0005u));
    SX_CHECK_EQ(diagnostics.LastCommandKind,
                uint32_t{D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED});
    SX_CHECK_EQ(diagnostics.LastCommandReserved, uint32_t{0x887A0005u});
    ReleaseGuest(guest);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(removed_device), 0);

    // The successful case is unchanged: a host allocator the host made is
    // counted as created and adds to neither outcome.
    uint64_t live_device = 0;
    const bool made_live = D3D12XboxCreateSyntheticDevice(&params, &live_device) == 0;
    SX_CHECK(made_live);
    SX_CHECK(live_device != 0);
    if (had_warp) _putenv_s("BLACKWALL_PREFER_WARP", saved_warp.c_str());
    void* live_guest = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(live_device, &live_guest), 0);
    SX_CHECK(live_guest != nullptr);
    D3D12XboxResetCommandAllocatorStats();
    void* created_allocator = nullptr;
    SX_CHECK_EQ((CallSlot(live_guest, kDevCreateCommandAllocator,
                          uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                          reinterpret_cast<uintptr_t>(&allocator_iid),
                          reinterpret_cast<uintptr_t>(&created_allocator))),
                intptr_t{0});
    SX_CHECK(created_allocator != nullptr);
    SX_CHECK_EQ(D3D12XboxGetCommandAllocatorStats(&stats), 0);
    SX_CHECK_EQ(stats.Created, uint64_t{1});
    SX_CHECK_EQ(stats.NullDeviceFallbacks, uint64_t{0});
    SX_CHECK_EQ(stats.HostRefusals, uint64_t{0});
    SX_CHECK_EQ(stats.LastRefusalCode, int32_t{0});
    ReleaseGuest(created_allocator);
    ReleaseGuest(live_guest);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(live_device), 0);

    std::cout << "[test_d3d12_xs_abi] #846: null-device inert allocator and S_OK, host "
                 "refusal 0x887A0005 with a null out pointer on the removal ring, and "
                 "the two outcomes counted apart\n";
    return 0;
}

// Issue #1103: the refused-handle field the shim [STATS] line carries, read
// from the same formatter the line uses, and the refusal getter's starting
// count before any registered heap exists. Device free.
int RunDescriptorHandleRefusalProbe() {
    char field[48] = {};
    FormatDescriptorHandleRefusedStatsField(field, sizeof(field), 7);
    SX_CHECK_EQ(std::string(field), std::string("deschandle_refused=7 "));
    FormatDescriptorHandleRefusedStatsField(field, sizeof(field), 0);
    SX_CHECK_EQ(std::string(field), std::string("deschandle_refused=0 "));
    FormatDescriptorHandleRefusedStatsField(field, sizeof(field), 1234567890ull);
    SX_CHECK_EQ(std::string(field), std::string("deschandle_refused=1234567890 "));
    FormatDescriptorHandleRefusedStatsField(nullptr, 0, 5);
    SX_CHECK_EQ(D3D12XboxGetDescriptorHandleRefusalCount(), uint64_t{0});
    return 0;
}

// Captures what the shim writes to stderr for one call, so the resource-creation
// latch log line can be checked for its text and its count.
template <typename Fn>
std::string CaptureLatchStderr(Fn&& run) {
    std::fflush(stderr);
    const int saved_fd = _dup(_fileno(stderr));
    char path[64];
    std::snprintf(path, sizeof(path), "bw_rc_latch_%ld.txt", static_cast<long>(_getpid()));
    std::FILE* file = nullptr;
    if (fopen_s(&file, path, "w+") != 0) file = nullptr;
    if (saved_fd < 0 || file == nullptr) return {};
    _dup2(_fileno(file), _fileno(stderr));
    run();
    std::fflush(stderr);
    _dup2(saved_fd, _fileno(stderr));
    _close(saved_fd);
    std::string out;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    if (size > 0) {
        out.resize(static_cast<size_t>(size));
        std::fseek(file, 0, SEEK_SET);
        out.resize(std::fread(&out[0], 1, out.size(), file));
    }
    std::fclose(file);
    std::remove(path);
    return out;
}

// Issue #1194: the resource-creation removal latch, device free. The latch seam
// takes the call name, the failure code and the removal reason a host device
// would have answered, so the latch, the single log line, the counted failure
// and the published device removal are checked without a device.
int RunResourceCreateRemovalLatchProbe() {
    // The [STATS] line formatter matches the contract.
    char stats_fields[96] = {};
    FormatResourceCreateRemovalStatsFields(stats_fields, sizeof(stats_fields), 3, 2);
    SX_CHECK_EQ(std::string(stats_fields),
                std::string("res_create_failures=3 res_create_removals=2 "));
    FormatResourceCreateRemovalStatsFields(stats_fields, sizeof(stats_fields), 0, 0);
    SX_CHECK_EQ(std::string(stats_fields),
                std::string("res_create_failures=0 res_create_removals=0 "));
    FormatResourceCreateRemovalStatsFields(nullptr, 0, 1, 1);

    // The one log line names the call, the failure code and the removal code.
    char line[192] = {};
    FormatResourceCreateRemovalLog(line, sizeof(line), "CreateCommittedResource", 0x887A0005u,
                                   0x887A0005u);
    const std::string text(line);
    SX_CHECK(text.find("CreateCommittedResource") != std::string::npos);
    SX_CHECK(text.find("hr=0x887A0005") != std::string::npos);
    SX_CHECK(text.find("reason=0x887A0005") != std::string::npos);
    FormatResourceCreateRemovalLog(nullptr, 0, "CreatePlacedResource", 1, 2);

    // Issue #1223: start from known-zero COM cache-record counters so the
    // published removal snapshot's zero-default keys are checked.
    BlackwallResetPipelineCacheDescStats();
    blackwall::gpu::ResetDeviceRemovalState();
    blackwall::gpu::DeviceRemovalStateFixed before;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&before);
    SX_CHECK(before.readable);
    SX_CHECK(!before.removed);

    const uint64_t failures_before = D3D12XboxGetResourceCreateFailureCount();
    const uint64_t removals_before = D3D12XboxGetResourceCreateRemovalCount();

    // One failed committed creation with a device-removal reason: one counted
    // failure, one counted removal, one latch, one log line naming the call.
    int32_t status = -1;
    const std::string captured = CaptureLatchStderr([&] {
        status = D3D12XboxNoteResourceCreateFailure(
            "CreateCommittedResource", static_cast<int32_t>(0x887A0005u),
            static_cast<int32_t>(0x887A0005u));
    });
    SX_CHECK_EQ(status, int32_t{0});
    SX_CHECK_EQ(D3D12XboxGetResourceCreateFailureCount(), failures_before + 1);
    SX_CHECK_EQ(D3D12XboxGetResourceCreateRemovalCount(), removals_before + 1);
    SX_CHECK_EQ(static_cast<size_t>(std::count(captured.begin(), captured.end(), '\n')),
                size_t{1});
    SX_CHECK(captured.find("CreateCommittedResource") != std::string::npos);
    SX_CHECK(captured.find("hr=0x887A0005") != std::string::npos);
    SX_CHECK(captured.find("reason=0x887A0005") != std::string::npos);

    blackwall::gpu::DeviceRemovalStateFixed latched;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&latched);
    SX_CHECK(latched.readable);
    SX_CHECK(latched.removed);
    SX_CHECK_EQ(latched.hresult, static_cast<int32_t>(0x887A0005u));
    // Issue #1223: the removal snapshot carries the five COM cache-record
    // counters, zero here because the COM cache-record path never ran.
    SX_CHECK_EQ(latched.snapshot.com_created, uint64_t{0});
    SX_CHECK_EQ(latched.snapshot.com_reused, uint64_t{0});
    SX_CHECK_EQ(latched.snapshot.com_resident, uint64_t{0});
    SX_CHECK_EQ(latched.snapshot.com_swept, uint64_t{0});
    SX_CHECK_EQ(latched.snapshot.com_ceiling_refused, uint64_t{0});
    const std::string removal_line =
        blackwall::gpu::FormatDeviceRemovalSnapshot(latched.snapshot);
    SX_CHECK(removal_line.find("com_created=0") != std::string::npos);
    SX_CHECK(removal_line.find("com_reused=0") != std::string::npos);
    SX_CHECK(removal_line.find("com_resident=0") != std::string::npos);
    SX_CHECK(removal_line.find("com_swept=0") != std::string::npos);
    SX_CHECK(removal_line.find("com_ceiling_refused=0") != std::string::npos);

    // A second failed creation with another removal reason counts its own
    // failure and removal, but the latch keeps the first reason and a plain
    // failed creation with a zero reason latches nothing and logs nothing.
    const std::string second = CaptureLatchStderr([&] {
        status = D3D12XboxNoteResourceCreateFailure(
            "CreateResourceAtAddressX", static_cast<int32_t>(0x887A0005u),
            static_cast<int32_t>(0x887A0006u));
    });
    SX_CHECK_EQ(status, int32_t{0});
    SX_CHECK_EQ(D3D12XboxGetResourceCreateFailureCount(), failures_before + 2);
    SX_CHECK_EQ(D3D12XboxGetResourceCreateRemovalCount(), removals_before + 2);
    SX_CHECK(second.find("CreateResourceAtAddressX") != std::string::npos);
    blackwall::gpu::ReadDeviceRemovalStateFixed(&latched);
    SX_CHECK_EQ(latched.hresult, static_cast<int32_t>(0x887A0005u));

    const std::string plain = CaptureLatchStderr([&] {
        status = D3D12XboxNoteResourceCreateFailure(
            "CreatePlacedResource", static_cast<int32_t>(0x8007000Eu), int32_t{0});
    });
    SX_CHECK_EQ(status, int32_t{0});
    SX_CHECK_EQ(D3D12XboxGetResourceCreateFailureCount(), failures_before + 3);
    SX_CHECK_EQ(D3D12XboxGetResourceCreateRemovalCount(), removals_before + 2);
    SX_CHECK(plain.empty());
    blackwall::gpu::ReadDeviceRemovalStateFixed(&latched);
    SX_CHECK_EQ(latched.hresult, static_cast<int32_t>(0x887A0005u));
    blackwall::gpu::ResetDeviceRemovalState();
    return 0;
}

// Issue #578: one clear and readback frame on a fresh allocator and list, used
// twice by the WARP forwarding probe so the pixel bytes before and after the
// SetResidencyPriority call can be compared. Returns 0 on success.
int RunClearReadbackFrame(void* device, void* queue, void* fence, void* target, uintptr_t rtv,
                          void* readback, uint64_t fence_value,
                          D3D12_RESOURCE_STATES before_state,
                          std::vector<uint8_t>* out_pixels) {
    void* allocator = nullptr;
    if (CallSlot(device, kDevCreateCommandAllocator, uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                 static_cast<void*>(nullptr), &allocator) != 0 || !allocator) {
        return 1;
    }
    void* list = nullptr;
    if (CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                 uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                 static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list) != 0 || !list) {
        return 1;
    }
    if (before_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = static_cast<ID3D12Resource*>(target);
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before_state;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (CallSlot(list, kF43ListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0}) != 0) {
            return 1;
        }
    }
    const float clear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    CallSlot(list, kF43ListClearRenderTargetView, rtv, clear, uintptr_t{0},
             static_cast<void*>(nullptr));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = static_cast<ID3D12Resource*>(target);
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (CallSlot(list, kF43ListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0}) != 0) {
        return 1;
    }
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = static_cast<ID3D12Resource*>(readback);
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = kF43Width;
    dst.PlacedFootprint.Footprint.Height = kF43Height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = kF43Width * 4u;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = static_cast<ID3D12Resource*>(target);
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    if (CallSlot(list, kF43ListCopyTextureRegion, &dst, uintptr_t{0}, uintptr_t{0},
                 uintptr_t{0}, &src, static_cast<void*>(nullptr)) != 0) {
        return 1;
    }
    if (CallSlot(list, kF43ListClose) != 0) return 1;
    void* lists[] = {list};
    if (CallSlot(queue, kF43QueueExecuteCommandLists, uintptr_t{1}, lists, uintptr_t{0}) != 0) {
        return 1;
    }
    if (CallSlot(queue, kF43QueueSignal, fence, fence_value, uintptr_t{0}) != 0) return 1;
    int spins = 0;
    while (static_cast<uint64_t>(CallSlot(fence, kF43FenceGetCompletedValue)) < fence_value &&
           spins < 20000) {
        Sleep(1);
        ++spins;
    }
    if (spins >= 20000) return 1;
    const uint64_t readback_bytes = static_cast<uint64_t>(kF43Width) * kF43Height * 4u;
    void* mapped = nullptr;
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
    if (CallSlot(readback, kF43ResMap, uintptr_t{0}, &read_range, &mapped) != 0 || !mapped) {
        return 1;
    }
    const auto* pixels = static_cast<const uint8_t*>(mapped);
    out_pixels->assign(pixels, pixels + readback_bytes);
    D3D12_RANGE no_write{0, 0};
    if (CallSlot(readback, kF43ResUnmap, uintptr_t{0}, &no_write) != 0) return 1;
    ReleaseGuest(list);
    ReleaseGuest(allocator);
    return 0;
}

// Issue #578: SetResidencyPriority forwarding on a WARP title device. The
// class B switch is armed for this probe only. Invalid calls are refused with
// E_INVALIDARG and counted, a supported priority is forwarded to the host
// resource and recorded, and a clear and readback recorded before and after the
// call produces byte-identical pixels.
int RunResidencyPriorityWarpProbe() {
    const char* previous_real = std::getenv("BLACKWALL_REAL_TITLE");
    const std::string saved_real = previous_real ? previous_real : "";
    const char* previous_policy = std::getenv("BLACKWALL_RESIDENCY_PRIORITY_POLICY");
    const std::string saved_policy = previous_policy ? previous_policy : "";
    _putenv_s("BLACKWALL_REAL_TITLE", "1");
    _putenv_s("BLACKWALL_RESIDENCY_PRIORITY_POLICY", "1");
    SX_CHECK_EQ(D3D12XboxResetResidencyPriorityStats(), 0);

    void* device = nullptr;
    ASSERT_OK((CreateParityDevice(0x20001u, &device)));
    D3D12XBOX_RESIDENCY_PRIORITY_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetResidencyPriorityStats(&stats), 0);
    SX_CHECK_EQ(stats.Applied, uint64_t{0});

    void* null_objects[] = {nullptr};
    uint32_t normal_word = static_cast<uint32_t>(D3D12_RESIDENCY_PRIORITY_NORMAL);
    SX_CHECK_EQ(CallSlot(device, kDevSetResidencyPriority, uintptr_t{1}, null_objects,
                         &normal_word), kInvalidArg);
    SX_CHECK_EQ(CallSlot(device, kDevSetResidencyPriority, uintptr_t{0},
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr)),
                kInvalidArg);
    SX_CHECK_EQ(D3D12XboxGetResidencyPriorityStats(&stats), 0);
    SX_CHECK_EQ(stats.Refused, uint64_t{2});
    SX_CHECK_EQ(stats.Requests, uint64_t{0});

    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = kF43Width;
    target_desc.Height = kF43Height;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target_desc.SampleDesc.Count = 1;
    D3D12_HEAP_PROPERTIES target_props{};
    target_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    void* target = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommittedResource, &target_props, uintptr_t{0},
                        &target_desc, uintptr_t{D3D12_RESOURCE_STATE_RENDER_TARGET},
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &target)));
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &rtv_heap_desc,
                        static_cast<void*>(nullptr), &rtv_heap)));
    const uintptr_t rtv = static_cast<uintptr_t>(CallSlot(rtv_heap, kF43HeapCpuStart));
    ASSERT_OK((CallSlot(device, kDevCreateRenderTargetView, target, static_cast<void*>(nullptr),
                        rtv)));
    const uint64_t readback_bytes = static_cast<uint64_t>(kF43Width) * kF43Height * 4u;
    void* readback = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK, readback_bytes,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
    SX_CHECK(readback != nullptr);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandQueue, &queue_desc,
                        static_cast<void*>(nullptr), &queue)));
    void* fence = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                        static_cast<void*>(nullptr), &fence)));

    SX_CHECK_EQ(D3D12XboxGetResidencyPriorityStats(&stats), 0);
    SX_CHECK(stats.Applied >= 2u);
    SX_CHECK(stats.AppliedRenderTarget >= 1u);
    SX_CHECK_EQ(stats.HostFailures, uint64_t{0});

    std::vector<uint8_t> before;
    SX_CHECK_EQ(RunClearReadbackFrame(device, queue, fence, target, rtv, readback, 1u,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET, &before), 0);

    void* request_objects[] = {target};
    uint32_t bad_word = 0x12345678u;
    SX_CHECK_EQ(CallSlot(device, kDevSetResidencyPriority, uintptr_t{1}, request_objects,
                         &bad_word), kInvalidArg);
    SX_CHECK_EQ(D3D12XboxGetResidencyPriorityStats(&stats), 0);
    SX_CHECK_EQ(stats.Refused, uint64_t{3});
    SX_CHECK_EQ(stats.Requests, uint64_t{0});

    uint32_t maximum_word = static_cast<uint32_t>(D3D12_RESIDENCY_PRIORITY_MAXIMUM);
    ASSERT_OK((CallSlot(device, kDevSetResidencyPriority, uintptr_t{1}, request_objects,
                        &maximum_word)));
    SX_CHECK_EQ(D3D12XboxGetResidencyPriorityStats(&stats), 0);
    SX_CHECK_EQ(stats.Requests, uint64_t{1});
    SX_CHECK_EQ(stats.HostFailures, uint64_t{0});
    SX_CHECK(stats.Applied >= 3u);
    SX_CHECK(stats.AppliedRenderTarget >= 2u);

    std::vector<uint8_t> after;
    SX_CHECK_EQ(RunClearReadbackFrame(device, queue, fence, target, rtv, readback, 2u,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE, &after), 0);
    SX_CHECK_EQ(before.size(), static_cast<size_t>(readback_bytes));
    SX_CHECK(before == after);
    const size_t centre = ((size_t{kF43Height} / 2) * kF43Width + kF43Width / 2) * 4;
    SX_CHECK(std::abs(static_cast<int>(after[centre + 0]) - 64) <= 2);
    SX_CHECK(std::abs(static_cast<int>(after[centre + 1]) - 128) <= 2);
    SX_CHECK(std::abs(static_cast<int>(after[centre + 2]) - 191) <= 2);
    SX_CHECK_EQ(after[centre + 3], uint8_t{255});

    ReleaseGuest(readback);
    ReleaseGuest(rtv_heap);
    ReleaseGuest(target);
    ReleaseGuest(fence);
    ReleaseGuest(queue);
    ReleaseGuest(device);
    _putenv_s("BLACKWALL_RESIDENCY_PRIORITY_POLICY", saved_policy.c_str());
    _putenv_s("BLACKWALL_REAL_TITLE", saved_real.c_str());
    std::cout << "[test_d3d12_xs_abi] #578: SetResidencyPriority forwarded on WARP and the "
                 "clear output is byte-identical before and after\n";
    return 0;
}

// Issue #944: the copy shape compatibility check on a live WARP title device.
// A matching CopyResource copies and its bytes are read back; unequal sample
// count, an out-of-range subresource, a block-compressed source against an
// uncompressed destination and a buffer-to-texture copy are each refused with a
// named reason and counted without reaching the host; a clipped region copy is
// narrowed and counted; and the same WARP device still reports S_OK and carries
// the following list after the refusals.
int RunCopyShapeCompatibilityWarpProbe() {
    namespace d3d12x = blackwall::gpu::d3d12x;
    constexpr int kCopyCompatListCopyResource = 17;
    constexpr int kCopyCompatListReset = 10;
    constexpr int kCopyCompatAllocatorReset = 8;
    constexpr int kCopyCompatDeviceGetRemovedReason = 37;
    const char* previous_real = std::getenv("BLACKWALL_REAL_TITLE");
    const std::string saved_real = previous_real ? previous_real : "";
    _putenv_s("BLACKWALL_REAL_TITLE", "1");
    SX_CHECK_EQ(D3D12XboxResetCopyCompatStats(), 0);
    D3D12XBOX_COPY_COMPAT_STATS stats{};

    void* device = nullptr;
    ASSERT_OK((CreateParityDevice(0x20001u, &device)));
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandQueue, &queue_desc,
                        static_cast<void*>(nullptr), &queue)));
    void* allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                        static_cast<void*>(nullptr), &allocator)));
    void* list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list)));
    void* fence = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                        static_cast<void*>(nullptr), &fence)));

    auto create_texture = [&](DXGI_FORMAT format, UINT depth_or_array, UINT mips,
                              UINT samples, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state) -> void* {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kF43Width;
        desc.Height = kF43Height;
        desc.DepthOrArraySize = static_cast<UINT16>(depth_or_array);
        desc.MipLevels = static_cast<UINT16>(mips);
        desc.Format = format;
        desc.SampleDesc.Count = samples;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = flags;
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        void* resource = nullptr;
        const intptr_t hr = CallSlot(device, kDevCreateCommittedResource, &props, uintptr_t{0},
                                     &desc, static_cast<uintptr_t>(state),
                                     static_cast<void*>(nullptr),
                                     static_cast<void*>(nullptr), &resource);
        if (hr != 0) return nullptr;
        return resource;
    };

    void* tex_source = create_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
    void* tex_copy = create_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    void* tex_clip = create_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1,
                                    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    void* tex_msaa = create_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 4,
                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
    void* tex_bc = create_texture(DXGI_FORMAT_BC1_UNORM, 1, 1, 1,
                                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    SX_CHECK(tex_source != nullptr);
    SX_CHECK(tex_copy != nullptr);
    SX_CHECK(tex_clip != nullptr);
    SX_CHECK(tex_msaa != nullptr);
    SX_CHECK(tex_bc != nullptr);

    const uint64_t readback_bytes = static_cast<uint64_t>(kF43Width) * kF43Height * 4u;
    void* readback = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK, readback_bytes,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
    SX_CHECK(readback != nullptr);
    void* upload = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_UPLOAD, 1024,
                                         D3D12_RESOURCE_STATE_GENERIC_READ);
    SX_CHECK(upload != nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &rtv_heap_desc,
                        static_cast<void*>(nullptr), &rtv_heap)));
    const uintptr_t rtv = static_cast<uintptr_t>(CallSlot(rtv_heap, kF43HeapCpuStart));
    ASSERT_OK((CallSlot(device, kDevCreateRenderTargetView, tex_source,
                        static_cast<void*>(nullptr), rtv)));

    const float clear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    CallSlot(list, kF43ListClearRenderTargetView, rtv, clear, uintptr_t{0},
             static_cast<void*>(nullptr));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = static_cast<ID3D12Resource*>(tex_source);
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ASSERT_OK((CallSlot(list, kF43ListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0})));
    ASSERT_OK((CallSlot(list, kCopyCompatListCopyResource, tex_copy, tex_source, uintptr_t{0})));
    barrier.Transition.pResource = static_cast<ID3D12Resource*>(tex_copy);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ASSERT_OK((CallSlot(list, kF43ListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0})));
    D3D12_TEXTURE_COPY_LOCATION readback_dst{};
    readback_dst.pResource = static_cast<ID3D12Resource*>(readback);
    readback_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    readback_dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    readback_dst.PlacedFootprint.Footprint.Width = kF43Width;
    readback_dst.PlacedFootprint.Footprint.Height = kF43Height;
    readback_dst.PlacedFootprint.Footprint.Depth = 1;
    readback_dst.PlacedFootprint.Footprint.RowPitch = kF43Width * 4u;
    D3D12_TEXTURE_COPY_LOCATION readback_src{};
    readback_src.pResource = static_cast<ID3D12Resource*>(tex_copy);
    readback_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    readback_src.SubresourceIndex = 0;
    ASSERT_OK((CallSlot(list, kF43ListCopyTextureRegion, &readback_dst, uintptr_t{0},
                        uintptr_t{0}, uintptr_t{0}, &readback_src, static_cast<void*>(nullptr))));
    ASSERT_OK((CallSlot(list, kF43ListClose)));
    void* lists[] = {list};
    ASSERT_OK((CallSlot(queue, kF43QueueExecuteCommandLists, uintptr_t{1}, lists,
                        uintptr_t{0})));
    ASSERT_OK((CallSlot(queue, kF43QueueSignal, fence, uintptr_t{1}, uintptr_t{0})));
    int spins = 0;
    while (static_cast<uint64_t>(CallSlot(fence, kF43FenceGetCompletedValue)) < 1u &&
           spins < 20000) {
        Sleep(1);
        ++spins;
    }
    SX_CHECK(spins < 20000);
    void* mapped = nullptr;
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
    ASSERT_OK((CallSlot(readback, kF43ResMap, uintptr_t{0}, &read_range, &mapped)));
    SX_CHECK(mapped != nullptr);
    const auto* pixels = static_cast<const uint8_t*>(mapped);
    const size_t centre = ((size_t{kF43Height} / 2) * kF43Width + kF43Width / 2) * 4;
    SX_CHECK(std::abs(static_cast<int>(pixels[centre + 0]) - 64) <= 2);
    SX_CHECK(std::abs(static_cast<int>(pixels[centre + 1]) - 128) <= 2);
    SX_CHECK(std::abs(static_cast<int>(pixels[centre + 2]) - 191) <= 2);
    D3D12_RANGE no_write{0, 0};
    ASSERT_OK((CallSlot(readback, kF43ResUnmap, uintptr_t{0}, &no_write)));

    // Refusals from here on, with fresh counters.
    SX_CHECK_EQ(D3D12XboxResetCopyCompatStats(), 0);
    ASSERT_OK((CallSlot(allocator, kCopyCompatAllocatorReset)));
    ASSERT_OK((CallSlot(list, kCopyCompatListReset, allocator, static_cast<void*>(nullptr))));

    // Unequal sample count.
    ASSERT_OK((CallSlot(list, kCopyCompatListCopyResource, tex_copy, tex_msaa, uintptr_t{0})));
    SX_CHECK_EQ(D3D12XboxGetCopyCompatStats(&stats), 0);
    SX_CHECK_EQ(stats.Refused, uint64_t{1});
    SX_CHECK_EQ(stats.LastRefusalReason,
                uint32_t{static_cast<uint32_t>(d3d12x::CopyRefusalReason::SampleCountMismatch)});

    // A subresource past the destination texture's one mip and one slice.
    D3D12_TEXTURE_COPY_LOCATION bad_dst{};
    bad_dst.pResource = static_cast<ID3D12Resource*>(tex_copy);
    bad_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    bad_dst.SubresourceIndex = 3;
    D3D12_TEXTURE_COPY_LOCATION texture_src{};
    texture_src.pResource = static_cast<ID3D12Resource*>(tex_source);
    texture_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    texture_src.SubresourceIndex = 0;
    ASSERT_OK((CallSlot(list, kF43ListCopyTextureRegion, &bad_dst, uintptr_t{0},
                        uintptr_t{0}, uintptr_t{0}, &texture_src, static_cast<void*>(nullptr))));
    SX_CHECK_EQ(D3D12XboxGetCopyCompatStats(&stats), 0);
    SX_CHECK_EQ(stats.Refused, uint64_t{2});
    SX_CHECK_EQ(stats.LastRefusalReason,
                uint32_t{static_cast<uint32_t>(d3d12x::CopyRefusalReason::SubresourceOutOfRange)});

    // Block-compressed source against an uncompressed destination.
    ASSERT_OK((CallSlot(list, kCopyCompatListCopyResource, tex_copy, tex_bc, uintptr_t{0})));
    SX_CHECK_EQ(D3D12XboxGetCopyCompatStats(&stats), 0);
    SX_CHECK_EQ(stats.Refused, uint64_t{3});
    SX_CHECK_EQ(stats.LastRefusalReason,
                uint32_t{static_cast<uint32_t>(d3d12x::CopyRefusalReason::BcUncompressedMismatch)});

    // A buffer resource as a texture copy source: buffer to texture.
    D3D12_TEXTURE_COPY_LOCATION buffer_src{};
    buffer_src.pResource = static_cast<ID3D12Resource*>(upload);
    buffer_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    buffer_src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION good_dst{};
    good_dst.pResource = static_cast<ID3D12Resource*>(tex_copy);
    good_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    good_dst.SubresourceIndex = 0;
    ASSERT_OK((CallSlot(list, kF43ListCopyTextureRegion, &good_dst, uintptr_t{0},
                        uintptr_t{0}, uintptr_t{0}, &buffer_src, static_cast<void*>(nullptr))));
    SX_CHECK_EQ(D3D12XboxGetCopyCompatStats(&stats), 0);
    SX_CHECK_EQ(stats.Refused, uint64_t{4});
    SX_CHECK_EQ(stats.Accepted, uint64_t{0});
    SX_CHECK_EQ(stats.Clipped, uint64_t{0});
    SX_CHECK_EQ(stats.LastRefusalReason,
                uint32_t{static_cast<uint32_t>(d3d12x::CopyRefusalReason::BufferToTexture)});

    // A region copy whose source extent is larger than the destination room is
    // clipped inside both and still recorded.
    D3D12_TEXTURE_COPY_LOCATION clip_dst{};
    clip_dst.pResource = static_cast<ID3D12Resource*>(tex_clip);
    clip_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    clip_dst.SubresourceIndex = 0;
    ASSERT_OK((CallSlot(list, kF43ListCopyTextureRegion, &clip_dst, uintptr_t{32},
                        uintptr_t{32}, uintptr_t{0}, &texture_src, static_cast<void*>(nullptr))));
    SX_CHECK_EQ(D3D12XboxGetCopyCompatStats(&stats), 0);
    SX_CHECK_EQ(stats.Accepted, uint64_t{1});
    SX_CHECK_EQ(stats.Clipped, uint64_t{1});
    SX_CHECK_EQ(stats.Refused, uint64_t{4});

    // The same list, carrying the refused and the clipped calls, still closes,
    // submits and completes, and the device is not removed.
    ASSERT_OK((CallSlot(list, kF43ListClose)));
    ASSERT_OK((CallSlot(queue, kF43QueueExecuteCommandLists, uintptr_t{1}, lists,
                        uintptr_t{0})));
    ASSERT_OK((CallSlot(queue, kF43QueueSignal, fence, uintptr_t{2}, uintptr_t{0})));
    spins = 0;
    while (static_cast<uint64_t>(CallSlot(fence, kF43FenceGetCompletedValue)) < 2u &&
           spins < 20000) {
        Sleep(1);
        ++spins;
    }
    SX_CHECK(spins < 20000);
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(device, kCopyCompatDeviceGetRemovedReason)),
                int32_t{0});

    ReleaseGuest(upload);
    ReleaseGuest(readback);
    ReleaseGuest(tex_bc);
    ReleaseGuest(tex_msaa);
    ReleaseGuest(tex_clip);
    ReleaseGuest(tex_copy);
    ReleaseGuest(tex_source);
    ReleaseGuest(rtv_heap);
    ReleaseGuest(fence);
    ReleaseGuest(list);
    ReleaseGuest(allocator);
    ReleaseGuest(queue);
    ReleaseGuest(device);
    _putenv_s("BLACKWALL_REAL_TITLE", saved_real.c_str());
    std::cout << "[test_d3d12_xs_abi] #944: matching copy read back, four refusals named "
                 "and counted without reaching the host, a clipped copy counted, and the "
                 "WARP device alive afterwards\n";
    return 0;
}

// Issue #928: the resolve validation plan on a live WARP title device. A
// matching multisampled-to-single-sample resolve is recorded whole and its
// bytes read back; an unlike base extent is recorded as the region bounded by
// both selected mips; a 3D texture, a single-sample source, an unsampled
// destination, an out-of-range subresource and a rectangle outside the selected
// mip are each refused before the host call; and the same WARP device still
// reports S_OK and carries a following valid resolve after the refusals.
int RunResolveValidationWarpProbe() {
    constexpr int kResolveListReset = 10;
    constexpr int kResolveAllocatorReset = 8;
    constexpr int kResolveDeviceGetRemovedReason = 37;
    const char* previous_real = std::getenv("BLACKWALL_REAL_TITLE");
    const std::string saved_real = previous_real ? previous_real : "";
    _putenv_s("BLACKWALL_REAL_TITLE", "1");

    void* device = nullptr;
    ASSERT_OK((CreateParityDevice(0x20001u, &device)));
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandQueue, &queue_desc,
                        static_cast<void*>(nullptr), &queue)));
    void* allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                        static_cast<void*>(nullptr), &allocator)));
    void* list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list)));
    void* fence = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                        static_cast<void*>(nullptr), &fence)));

    auto create_texture = [&](D3D12_RESOURCE_DIMENSION dimension, UINT width, UINT height,
                              UINT depth_or_array, UINT mips, UINT samples,
                              D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state) -> void* {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = dimension;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = static_cast<UINT16>(depth_or_array);
        desc.MipLevels = static_cast<UINT16>(mips);
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = samples;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = flags;
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        void* resource = nullptr;
        const intptr_t hr = CallSlot(device, kDevCreateCommittedResource, &props, uintptr_t{0},
                                     &desc, static_cast<uintptr_t>(state),
                                     static_cast<void*>(nullptr),
                                     static_cast<void*>(nullptr), &resource);
        if (hr != 0) return nullptr;
        return resource;
    };

    void* src_msaa = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, kF43Width, kF43Height,
                                    1, 1, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
    void* dst_64 = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, kF43Width, kF43Height,
                                  1, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                  D3D12_RESOURCE_STATE_COMMON);
    void* dst_32 = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 32, 32,
                                  1, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                  D3D12_RESOURCE_STATE_COMMON);
    void* src_1x = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, kF43Width, kF43Height,
                                  1, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                  D3D12_RESOURCE_STATE_COMMON);
    void* dst_msaa = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, kF43Width, kF43Height,
                                    1, 1, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
    void* tex_3d = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 16, 16, 4, 1, 1,
                                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    SX_CHECK(src_msaa != nullptr);
    SX_CHECK(dst_64 != nullptr);
    SX_CHECK(dst_32 != nullptr);
    SX_CHECK(src_1x != nullptr);
    SX_CHECK(dst_msaa != nullptr);
    SX_CHECK(tex_3d != nullptr);

    const uint64_t readback_bytes = static_cast<uint64_t>(kF43Width) * kF43Height * 4u;
    void* readback = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK, readback_bytes,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
    void* readback_after = CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK, readback_bytes,
                                                 D3D12_RESOURCE_STATE_COPY_DEST);
    SX_CHECK(readback != nullptr);
    SX_CHECK(readback_after != nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &rtv_heap_desc,
                        static_cast<void*>(nullptr), &rtv_heap)));
    const uintptr_t rtv = static_cast<uintptr_t>(CallSlot(rtv_heap, kF43HeapCpuStart));
    ASSERT_OK((CallSlot(device, kDevCreateRenderTargetView, src_msaa,
                        static_cast<void*>(nullptr), rtv)));

    const float clear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    CallSlot(list, kF43ListClearRenderTargetView, rtv, clear, uintptr_t{0},
             static_cast<void*>(nullptr));

    auto transition = [&](void* resource, D3D12_RESOURCE_STATES before,
                          D3D12_RESOURCE_STATES after) -> int {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = static_cast<ID3D12Resource*>(resource);
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        ASSERT_OK((CallSlot(list, kF43ListResourceBarrier, uintptr_t{1}, &barrier, uintptr_t{0})));
        return 0;
    };

    auto copy_to_readback = [&](void* destination, void* destination_readback) -> int {
        D3D12_TEXTURE_COPY_LOCATION readback_dst{};
        readback_dst.pResource = static_cast<ID3D12Resource*>(destination_readback);
        readback_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        readback_dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        readback_dst.PlacedFootprint.Footprint.Width = kF43Width;
        readback_dst.PlacedFootprint.Footprint.Height = kF43Height;
        readback_dst.PlacedFootprint.Footprint.Depth = 1;
        readback_dst.PlacedFootprint.Footprint.RowPitch = kF43Width * 4u;
        D3D12_TEXTURE_COPY_LOCATION readback_src{};
        readback_src.pResource = static_cast<ID3D12Resource*>(destination);
        readback_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        readback_src.SubresourceIndex = 0;
        ASSERT_OK((CallSlot(list, kF43ListCopyTextureRegion, &readback_dst, uintptr_t{0},
                            uintptr_t{0}, uintptr_t{0}, &readback_src,
                            static_cast<void*>(nullptr))));
        return 0;
    };

    auto wait_for_fence = [&](uint64_t value) -> int {
        int spins = 0;
        while (static_cast<uint64_t>(CallSlot(fence, kF43FenceGetCompletedValue)) < value &&
               spins < 20000) {
            Sleep(1);
            ++spins;
        }
        SX_CHECK(spins < 20000);
        return 0;
    };

    auto submit_list = [&]() -> int {
        ASSERT_OK((CallSlot(list, kF43ListClose)));
        void* lists[] = {list};
        ASSERT_OK((CallSlot(queue, kQueueExecuteCommandLists, uintptr_t{1}, lists,
                            uintptr_t{0})));
        return 0;
    };

    auto check_cleared_centre = [&](void* source_readback) -> int {
        void* mapped = nullptr;
        D3D12_RANGE read_range{0, static_cast<SIZE_T>(readback_bytes)};
        ASSERT_OK((CallSlot(source_readback, kF43ResMap, uintptr_t{0}, &read_range, &mapped)));
        SX_CHECK(mapped != nullptr);
        const auto* pixels = static_cast<const uint8_t*>(mapped);
        const size_t centre = ((size_t{kF43Height} / 2) * kF43Width + kF43Width / 2) * 4;
        SX_CHECK(std::abs(static_cast<int>(pixels[centre + 0]) - 64) <= 2);
        SX_CHECK(std::abs(static_cast<int>(pixels[centre + 1]) - 128) <= 2);
        SX_CHECK(std::abs(static_cast<int>(pixels[centre + 2]) - 191) <= 2);
        D3D12_RANGE no_write{0, 0};
        ASSERT_OK((CallSlot(source_readback, kF43ResUnmap, uintptr_t{0}, &no_write)));
        return 0;
    };

    // A matching multisampled-to-single-sample pair records whole and reads back.
    ASSERT_OK((transition(src_msaa, D3D12_RESOURCE_STATE_RENDER_TARGET,
                          D3D12_RESOURCE_STATE_RESOLVE_SOURCE)));
    ASSERT_OK((transition(dst_64, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_RESOLVE_DEST)));
    ASSERT_OK((CallSlot(list, kListResolveSubresource, dst_64, uintptr_t{0}, src_msaa,
                        uintptr_t{0}, uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM}, uintptr_t{0})));
    ASSERT_OK((transition(dst_64, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                          D3D12_RESOURCE_STATE_COPY_SOURCE)));
    ASSERT_OK((copy_to_readback(dst_64, readback)));
    ASSERT_OK((submit_list()));
    ASSERT_OK((CallSlot(queue, kQueueSignal, fence, uintptr_t{1}, uintptr_t{0})));
    ASSERT_OK((wait_for_fence(1u)));
    ASSERT_OK((check_cleared_centre(readback)));

    // Refusals: 3D texture, single-sample source, mismatched destination sample
    // count, out-of-range subresource and a rectangle outside the selected mip.
    // Issue #1018: a refused resolve returns E_INVALIDARG instead of S_OK.
    ASSERT_OK((CallSlot(allocator, kResolveAllocatorReset)));
    ASSERT_OK((CallSlot(list, kResolveListReset, allocator, static_cast<void*>(nullptr))));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(list, kListResolveSubresource, tex_3d, uintptr_t{0},
                                              src_msaa, uintptr_t{0},
                                              uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                                              uintptr_t{0})),
                static_cast<int32_t>(E_INVALIDARG));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(list, kListResolveSubresource, dst_64, uintptr_t{0},
                                              src_1x, uintptr_t{0},
                                              uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                                              uintptr_t{0})),
                static_cast<int32_t>(E_INVALIDARG));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(list, kListResolveSubresource, dst_msaa, uintptr_t{0},
                                              src_msaa, uintptr_t{0},
                                              uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                                              uintptr_t{0})),
                static_cast<int32_t>(E_INVALIDARG));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(list, kListResolveSubresource, dst_64, uintptr_t{3},
                                              src_msaa, uintptr_t{0},
                                              uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                                              uintptr_t{0})),
                static_cast<int32_t>(E_INVALIDARG));
    D3D12_RECT outside{0, 0, static_cast<LONG>(kF43Width * 2),
                       static_cast<LONG>(kF43Height)};
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(list, kListResolveSubresourceRegion, dst_64,
                                              uintptr_t{0}, uintptr_t{0}, uintptr_t{0}, src_msaa,
                                              uintptr_t{0}, &outside,
                                              uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                                              uintptr_t{D3D12_RESOLVE_MODE_AVERAGE})),
                static_cast<int32_t>(E_INVALIDARG));
    // Unlike base extent records the region bounded by both selected mips.
    D3D12_RECT full{0, 0, static_cast<LONG>(kF43Width), static_cast<LONG>(kF43Height)};
    ASSERT_OK((CallSlot(list, kListResolveSubresourceRegion, dst_32, uintptr_t{0}, uintptr_t{0},
                        uintptr_t{0}, src_msaa, uintptr_t{0}, &full,
                        uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                        uintptr_t{D3D12_RESOLVE_MODE_AVERAGE})));
    ASSERT_OK((CallSlot(list, kListResolveSubresource, dst_32, uintptr_t{0}, src_msaa,
                        uintptr_t{0}, uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM}, uintptr_t{0})));
    ASSERT_OK((submit_list()));
    ASSERT_OK((CallSlot(queue, kQueueSignal, fence, uintptr_t{2}, uintptr_t{0})));
    ASSERT_OK((wait_for_fence(2u)));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(device, kResolveDeviceGetRemovedReason)),
                int32_t{0});

    // The same WARP device still resolves a following valid pair and reads it back.
    ASSERT_OK((CallSlot(allocator, kResolveAllocatorReset)));
    ASSERT_OK((CallSlot(list, kResolveListReset, allocator, static_cast<void*>(nullptr))));
    void* dst_after = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, kF43Width, kF43Height,
                                     1, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_COMMON);
    SX_CHECK(dst_after != nullptr);
    ASSERT_OK((transition(dst_after, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_RESOLVE_DEST)));
    ASSERT_OK((CallSlot(list, kListResolveSubresource, dst_after, uintptr_t{0}, src_msaa,
                        uintptr_t{0}, uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM}, uintptr_t{0})));
    ASSERT_OK((transition(dst_after, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                          D3D12_RESOURCE_STATE_COPY_SOURCE)));
    ASSERT_OK((copy_to_readback(dst_after, readback_after)));
    ASSERT_OK((submit_list()));
    ASSERT_OK((CallSlot(queue, kQueueSignal, fence, uintptr_t{3}, uintptr_t{0})));
    ASSERT_OK((wait_for_fence(3u)));
    ASSERT_OK((check_cleared_centre(readback_after)));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(device, kResolveDeviceGetRemovedReason)),
                int32_t{0});

    // Issue #1018: a non-average resolve mode (decompress) is not held to the
    // average MSAA plan, so a single-sample pair reaches the host as S_OK.
    ASSERT_OK((CallSlot(allocator, kResolveAllocatorReset)));
    ASSERT_OK((CallSlot(list, kResolveListReset, allocator, static_cast<void*>(nullptr))));
    void* dec_src = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16, 16, 1, 1, 1,
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    void* dec_dst = create_texture(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16, 16, 1, 1, 1,
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
    SX_CHECK(dec_src != nullptr && dec_dst != nullptr);
    ASSERT_OK((transition(dec_src, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_RESOLVE_SOURCE)));
    ASSERT_OK((transition(dec_dst, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_RESOLVE_DEST)));
    D3D12_RECT dec_rect{0, 0, 16, 16};
    ASSERT_OK((CallSlot(list, kListResolveSubresourceRegion, dec_dst, uintptr_t{0}, uintptr_t{0},
                        uintptr_t{0}, dec_src, uintptr_t{0}, &dec_rect,
                        uintptr_t{DXGI_FORMAT_R8G8B8A8_UNORM},
                        uintptr_t{D3D12_RESOLVE_MODE_DECOMPRESS})));
    ASSERT_OK((submit_list()));
    ASSERT_OK((CallSlot(queue, kQueueSignal, fence, uintptr_t{4}, uintptr_t{0})));
    ASSERT_OK((wait_for_fence(4u)));
    SX_CHECK_EQ(static_cast<int32_t>(CallSlot(device, kResolveDeviceGetRemovedReason)),
                int32_t{0});

    ReleaseGuest(dec_dst);
    ReleaseGuest(dec_src);
    ReleaseGuest(dst_after);
    ReleaseGuest(readback_after);
    ReleaseGuest(readback);
    ReleaseGuest(rtv_heap);
    ReleaseGuest(tex_3d);
    ReleaseGuest(dst_msaa);
    ReleaseGuest(src_1x);
    ReleaseGuest(dst_32);
    ReleaseGuest(dst_64);
    ReleaseGuest(src_msaa);
    ReleaseGuest(fence);
    ReleaseGuest(list);
    ReleaseGuest(allocator);
    ReleaseGuest(queue);
    ReleaseGuest(device);
    _putenv_s("BLACKWALL_REAL_TITLE", saved_real.c_str());
    std::cout << "[test_d3d12_xs_abi] #928: matching resolve read back, unlike base "
                 "recorded as a bounded region, five refusals skipped, and the WARP device "
                 "alive and resolving afterwards\n";
    return 0;
}

}  // namespace
#endif  // _WIN32

// Issue #830: the guest-call exception boundary driven device free through the
// shim's own export. A throwing step is contained and answered with E_FAIL, the
// count moves once per contained throw, the [STATS] field the shim line carries
// names that count, and a non-throwing call returns its own answer with no
// count. The tree before the change had no boundary export or counter, so this
// probe fails against it.
namespace {

intptr_t ThrowingBoundaryStep(void* context) {
    (void)context;
    throw std::runtime_error("injected throwing step");
}

intptr_t ThrowingIntBoundaryStep(void* context) {
    (void)context;
    throw 7;
}

intptr_t CleanBoundaryStep(void* context) {
    auto* calls = static_cast<int*>(context);
    if (calls != nullptr) *calls += 1;
    return 0x42;
}

}  // namespace

// Issue #833: the console sampler description decoded at the sampler-create
// slot, pinned device free: a point sampler with clamp, an anisotropic sampler
// with LOD clamps and a comparison sampler decode; a short, null or
// out-of-domain block stages the linear-wrap stand-in.
int RunConsoleSamplerSlotDecodeDeviceFree() {
    using blackwall::gpu::ConsoleSamplerSlotPlan;
    using blackwall::gpu::HostSamplerDesc;
    const auto plan_of = [](const uint32_t* words, uint64_t bytes) {
        return blackwall::gpu::PlanConsoleSamplerSlot(words, bytes, false);
    };
    const HostSamplerDesc linear_wrap = blackwall::gpu::ConsoleLinearWrapSampler();
    SX_CHECK_EQ(linear_wrap.filter, uint32_t{0x15});  // MIN_MAG_MIP_LINEAR
    SX_CHECK_EQ(linear_wrap.address_u, uint32_t{1});  // WRAP
    SX_CHECK_EQ(linear_wrap.max_anisotropy, uint32_t{1});
    SX_CHECK_EQ(linear_wrap.comparison_func, uint32_t{8});  // NEVER
    SX_CHECK(linear_wrap.max_lod > 3.0e+38f);

    // Point filter with clamp on the three axes.
    uint32_t words[27] = {};
    words[6] = words[7] = words[8] = 3u;
    ConsoleSamplerSlotPlan plan = plan_of(words, sizeof(words));
    SX_CHECK(plan.decoded);
    SX_CHECK_EQ(plan.desc.filter, uint32_t{0});
    SX_CHECK_EQ(plan.desc.address_u, uint32_t{3});
    SX_CHECK_EQ(plan.desc.address_v, uint32_t{3});
    SX_CHECK_EQ(plan.desc.address_w, uint32_t{3});
    SX_CHECK_EQ(plan.desc.max_anisotropy, uint32_t{1});

    // Anisotropy above one with LOD clamps, bias and three address modes.
    uint32_t aniso[27] = {};
    aniso[1] = aniso[2] = aniso[3] = 2u;  // anisotropic, linear mips
    aniso[6] = 1u;                        // wrap
    aniso[7] = 3u;                        // clamp
    aniso[8] = 4u;                        // border
    aniso[9] = ConsoleFloatBits(0.5f);
    aniso[10] = ConsoleFloatBits(12.0f);
    aniso[11] = ConsoleFloatBits(-1.25f);
    aniso[13] = 8u;
    plan = plan_of(aniso, sizeof(aniso));
    SX_CHECK(plan.decoded);
    SX_CHECK_EQ(plan.desc.filter, uint32_t{0x55});  // anisotropic, linear mips
    SX_CHECK_EQ(plan.desc.address_u, uint32_t{1});
    SX_CHECK_EQ(plan.desc.address_v, uint32_t{3});
    SX_CHECK_EQ(plan.desc.address_w, uint32_t{4});
    SX_CHECK_EQ(plan.desc.max_anisotropy, uint32_t{8});
    SX_CHECK(std::fabs(plan.desc.min_lod - 0.5f) < 1e-6f);
    SX_CHECK(std::fabs(plan.desc.max_lod - 12.0f) < 1e-6f);
    SX_CHECK(std::fabs(plan.desc.mip_lod_bias - (-1.25f)) < 1e-6f);

    // Max anisotropy clamps to the host's 1..16 range.
    uint32_t aniso_clamp[27] = {};
    std::memcpy(aniso_clamp, aniso, sizeof(aniso_clamp));
    aniso_clamp[13] = 64u;
    plan = plan_of(aniso_clamp, sizeof(aniso_clamp));
    SX_CHECK(plan.decoded);
    SX_CHECK_EQ(plan.desc.max_anisotropy, uint32_t{16});

    // Comparison sampler: the reduction bits carry the comparison function.
    uint32_t compare[27] = {};
    compare[1] = compare[2] = 1u;  // linear
    compare[3] = 2u;               // linear mip
    compare[16] = 4u;              // less-or-equal
    compare[17] = ConsoleFloatBits(0.25f);
    compare[18] = ConsoleFloatBits(0.5f);
    compare[19] = ConsoleFloatBits(0.75f);
    compare[20] = ConsoleFloatBits(1.0f);
    plan = plan_of(compare, sizeof(compare));
    SX_CHECK(plan.decoded);
    SX_CHECK_EQ(plan.desc.filter & 0x80u, 0x80u);
    SX_CHECK_EQ(plan.desc.filter & 0x7Fu, 0x15u);
    SX_CHECK_EQ(plan.desc.comparison_func, uint32_t{4});
    SX_CHECK(std::fabs(plan.desc.border_color[0] - 0.25f) < 1e-6f);
    SX_CHECK(std::fabs(plan.desc.border_color[1] - 0.5f) < 1e-6f);
    SX_CHECK(std::fabs(plan.desc.border_color[2] - 0.75f) < 1e-6f);
    SX_CHECK(std::fabs(plan.desc.border_color[3] - 1.0f) < 1e-6f);

    // A NaN LOD or bias falls to zero, and without a mip filter the max LOD
    // follows the min LOD.
    uint32_t nan_lod[27] = {};
    nan_lod[1] = nan_lod[2] = 2u;  // anisotropic
    nan_lod[3] = 0u;               // point mips: max LOD follows min LOD
    nan_lod[9] = 0x7FC00000u;      // quiet NaN min LOD
    nan_lod[11] = 0x7FC00000u;     // quiet NaN bias
    nan_lod[13] = 2u;
    plan = plan_of(nan_lod, sizeof(nan_lod));
    SX_CHECK(plan.decoded);
    SX_CHECK_EQ(plan.desc.min_lod, 0.0f);
    SX_CHECK_EQ(plan.desc.max_lod, 0.0f);
    SX_CHECK_EQ(plan.desc.mip_lod_bias, 0.0f);

    // A short block (under the 108 bytes of 27 dwords) and a null block fall
    // back to the linear-wrap stand-in; exactly 108 bytes decodes.
    const ConsoleSamplerSlotPlan short_plan = plan_of(aniso, 63u);
    SX_CHECK(!short_plan.decoded);
    SX_CHECK_EQ(short_plan.desc.filter, linear_wrap.filter);
    SX_CHECK_EQ(short_plan.desc.max_lod, linear_wrap.max_lod);
    SX_CHECK(!plan_of(nullptr, sizeof(aniso)).decoded);
    SX_CHECK(plan_of(aniso, sizeof(aniso)).decoded);

    // An out-of-domain enumerated field is an invalid block and falls back.
    const auto invalid = [&](size_t index, uint32_t value) {
        uint32_t bad[27] = {};
        bad[1] = bad[2] = bad[6] = bad[7] = bad[8] = 1u;
        bad[3] = 2u;
        bad[index] = value;
        SX_CHECK(!blackwall::gpu::ConsoleSamplerBlockValid(bad));
        const ConsoleSamplerSlotPlan bad_plan = plan_of(bad, sizeof(bad));
        SX_CHECK(!bad_plan.decoded);
        SX_CHECK_EQ(bad_plan.desc.filter, linear_wrap.filter);
        return 0;
    };
    invalid(1u, 4u);
    invalid(2u, 9u);
    invalid(3u, 7u);
    invalid(5u, 3u);
    invalid(6u, 6u);
    invalid(7u, 0xFFu);
    invalid(8u, 9u);
    invalid(16u, 9u);

    // The static border colour enum nearest a decoded border colour.
    HostSamplerDesc desc;
    SX_CHECK_EQ(blackwall::gpu::StaticBorderColorOfHostSampler(desc), uint32_t{0});
    desc.border_color[3] = 1.0f;
    SX_CHECK_EQ(blackwall::gpu::StaticBorderColorOfHostSampler(desc), uint32_t{1});
    desc.border_color[0] = desc.border_color[1] = desc.border_color[2] = 1.0f;
    SX_CHECK_EQ(blackwall::gpu::StaticBorderColorOfHostSampler(desc), uint32_t{2});
    return 0;
}

int RunGuestCallExceptionBoundaryProbe() {
    using blackwall::gdk::FormatContainedHostExceptionStatsField;
    using blackwall::gdk::kGuestCallFailureHresult;

    BlackwallResetContainedHostExceptionCount();
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{0});

    // An injected throwing step is contained, counted once and answered E_FAIL;
    // the process continues at the next statement.
    const intptr_t thrown =
        BlackwallRunGuestCallBoundary("InjectedStep", &ThrowingBoundaryStep, nullptr);
    SX_CHECK_EQ(thrown, kGuestCallFailureHresult);
    SX_CHECK_EQ(static_cast<int32_t>(thrown), static_cast<int32_t>(0x80004005u));
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{1});

    // A non-std throw goes through the catch-all and counts once as well.
    const intptr_t thrown_int =
        BlackwallRunGuestCallBoundary("InjectedIntStep", &ThrowingIntBoundaryStep, nullptr);
    SX_CHECK_EQ(thrown_int, kGuestCallFailureHresult);
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{2});

    // The [STATS] field the shim line carries names the same counter.
    char field[48] = {};
    FormatContainedHostExceptionStatsField(field, sizeof(field),
                                           BlackwallContainedHostExceptionCount());
    SX_CHECK_EQ(std::string(field), std::string("hostexc=2 "));

    // A non-throwing call keeps its own answer and adds no count.
    int calls = 0;
    const intptr_t clean = BlackwallRunGuestCallBoundary("CleanStep", &CleanBoundaryStep, &calls);
    SX_CHECK_EQ(clean, static_cast<intptr_t>(0x42));
    SX_CHECK_EQ(calls, 1);
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{2});

    // A missing step is refused before anything runs or counts.
    SX_CHECK_EQ(BlackwallRunGuestCallBoundary("NoStep", nullptr, nullptr),
                static_cast<intptr_t>(static_cast<int32_t>(0x80070057u)));
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{2});

    BlackwallResetContainedHostExceptionCount();
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{0});
    return 0;
}

// Issue #936: the guest-call exception boundary over every proxy vtable slot.
// Device free: the shim's own built tables are reached through its exports,
// a throwing implementation is injected on a sampled queue, resource,
// descriptor-heap and probe slot, and a non-throwing call through a guarded
// slot is measured to allocate nothing.
int RunProxySlotExceptionBoundaryProbe() {
    using blackwall::gdk::ContainedHostExceptionSite;
    using blackwall::gdk::FormatContainedHostExceptionSiteFields;
    using blackwall::gdk::kGuestCallFailureHresult;

    // The per-call-site [STATS] field formatter: one named field per site in
    // order, a null name skipped, and only whole fields that fit written.
    {
        const ContainedHostExceptionSite sites[] = {
            {"hostexc_gfxpso", 2}, {"hostexc_queue", 1}, {nullptr, 9}, {"hostexc_rsrc", 0}};
        char field[128] = {};
        FormatContainedHostExceptionSiteFields(field, sizeof(field), sites, 4);
        SX_CHECK_EQ(std::string(field),
                    std::string("hostexc_gfxpso=2 hostexc_queue=1 hostexc_rsrc=0 "));
        char first_only[18] = {};
        FormatContainedHostExceptionSiteFields(first_only, sizeof(first_only), sites, 4);
        SX_CHECK_EQ(std::string(first_only), std::string("hostexc_gfxpso=2 "));
        char none[4] = {};
        FormatContainedHostExceptionSiteFields(none, sizeof(none), sites, 4);
        SX_CHECK_EQ(std::string(none), std::string(""));
        FormatContainedHostExceptionSiteFields(nullptr, 0, sites, 4);
        FormatContainedHostExceptionSiteFields(field, sizeof(field), nullptr, 0);
        SX_CHECK_EQ(std::string(field), std::string(""));
    }

    // Every proxy family the shim builds exposes its built table, starting at
    // slot 0 (QueryInterface), and invalid queries are refused.
    using SlotFn = intptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
    for (uint32_t family = 0; family < D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT; ++family) {
        void* handler = nullptr;
        SX_CHECK_EQ(BlackwallGetProxySlotHandler(family, 0, &handler), 0);
        SX_CHECK(handler != nullptr);
    }
    {
        void* handler = nullptr;
        SX_CHECK_EQ(BlackwallGetProxySlotHandler(D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT, 0,
                                                 &handler),
                    -1);
        SX_CHECK_EQ(BlackwallGetProxySlotHandler(D3D12XBOX_PROXY_VTABLE_DEVICE, 200,
                                                 &handler),
                    -1);
        SX_CHECK_EQ(BlackwallGetProxySlotHandler(D3D12XBOX_PROXY_VTABLE_DEVICE, 0, nullptr),
                    -1);
        SX_CHECK_EQ(BlackwallArmProxySlotThrow(D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT, 0, 1), -1);
        SX_CHECK_EQ(BlackwallArmProxySlotThrow(D3D12XBOX_PROXY_VTABLE_DEVICE, 1000, 1), -1);
        SX_CHECK_EQ(BlackwallArmProxySlotThrow(D3D12XBOX_PROXY_VTABLE_DEVICE, 0, 9), -2);
    }

    BlackwallResetContainedHostExceptionCount();
    BlackwallDisarmProxySlotThrow();
    D3D12XBOX_GUEST_CALL_EXCEPTION_STATS stats{};
    SX_CHECK_EQ(BlackwallGetGuestCallExceptionStats(nullptr), -1);
    SX_CHECK_EQ(BlackwallGetGuestCallExceptionStats(&stats), 0);
    SX_CHECK_EQ(stats.Total, uint64_t{0});
    for (uint32_t family = 0; family < D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT; ++family) {
        SX_CHECK_EQ(stats.ProxyFamilies[family], uint64_t{0});
    }
    for (uint32_t site = 0; site < D3D12XBOX_GUEST_CALL_CALLBACK_SITE_COUNT; ++site) {
        SX_CHECK_EQ(stats.CallbackSites[site], uint64_t{0});
    }

    // Sampled proxy slots: the queue Signal slot, the resource GetDesc slot,
    // the descriptor-heap GetDesc slot and a device probe slot (a non-std
    // throw, so the catch-all path is exercised through a slot as well). With
    // a throwing implementation armed on the slot, the real built table entry
    // answers E_FAIL, moves its own slot counter and the total once, and the
    // process carries on at the next statement.
    struct SampledSlot {
        uint32_t family;
        uint32_t slot;
        uint32_t mode;
    };
    const SampledSlot samples[] = {
        {D3D12XBOX_PROXY_VTABLE_COMMAND_QUEUE, 14, 1},
        {D3D12XBOX_PROXY_VTABLE_RESOURCE, 10, 1},
        {D3D12XBOX_PROXY_VTABLE_DESCRIPTOR_HEAP, 8, 1},
        {D3D12XBOX_PROXY_VTABLE_DEVICE, 46, 2},
    };
    uint64_t expected_total = 0;
    for (const SampledSlot& sample : samples) {
        void* handler = nullptr;
        SX_CHECK_EQ(BlackwallGetProxySlotHandler(sample.family, sample.slot, &handler), 0);
        SX_CHECK(handler != nullptr);
        SX_CHECK_EQ(BlackwallArmProxySlotThrow(sample.family, sample.slot, sample.mode), 0);
        const intptr_t thrown = reinterpret_cast<SlotFn>(handler)(nullptr, 0, 0, 0);
        SX_CHECK_EQ(thrown, kGuestCallFailureHresult);
        SX_CHECK_EQ(static_cast<int32_t>(thrown), static_cast<int32_t>(0x80004005u));
        ++expected_total;
        SX_CHECK_EQ(BlackwallProxySlotExceptionCount(sample.family, sample.slot), uint64_t{1});
        SX_CHECK_EQ(BlackwallGetGuestCallExceptionStats(&stats), 0);
        SX_CHECK_EQ(stats.Total, expected_total);
        SX_CHECK_EQ(stats.ProxyFamilies[sample.family], uint64_t{1});
        // The callback call sites stay apart from the proxy slot counters.
        for (uint32_t site = 0; site < D3D12XBOX_GUEST_CALL_CALLBACK_SITE_COUNT; ++site) {
            SX_CHECK_EQ(stats.CallbackSites[site], uint64_t{0});
        }
        // A different slot of the same family is not moved by this throw.
        SX_CHECK_EQ(BlackwallProxySlotExceptionCount(sample.family, sample.slot + 1),
                    uint64_t{0});
        BlackwallDisarmProxySlotThrow();
        SX_CHECK_EQ(BlackwallArmProxySlotThrow(sample.family, sample.slot, sample.mode), 0);
        SX_CHECK_EQ(BlackwallProxySlotExceptionCount(sample.family, sample.slot), uint64_t{1});
        BlackwallDisarmProxySlotThrow();
    }

    // A non-throwing call through a guarded slot runs the real handler: the
    // descriptor-heap GetDesc entry refuses a null description with
    // E_INVALIDARG before any host call, adds no contained count and makes no
    // C++ allocation.
    {
        void* desc_handler = nullptr;
        SX_CHECK_EQ(BlackwallGetProxySlotHandler(D3D12XBOX_PROXY_VTABLE_DESCRIPTOR_HEAP, 8,
                                                 &desc_handler),
                    0);
        SX_CHECK(desc_handler != nullptr);
        const uint64_t total_before = BlackwallContainedHostExceptionCount();
        g_allocation_count.store(0, std::memory_order_relaxed);
        g_count_allocations.store(true, std::memory_order_release);
        const intptr_t answer = reinterpret_cast<SlotFn>(desc_handler)(nullptr, 0, 0, 0);
        g_count_allocations.store(false, std::memory_order_release);
        const uint64_t allocations = g_allocation_count.load(std::memory_order_relaxed);
        SX_CHECK_EQ(allocations, uint64_t{0});
        SX_CHECK_EQ(static_cast<uint32_t>(answer), uint32_t{0x80070057u});
        SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), total_before);
        SX_CHECK_EQ(BlackwallProxySlotExceptionCount(D3D12XBOX_PROXY_VTABLE_DESCRIPTOR_HEAP, 8),
                    uint64_t{1});
    }

    // Issue #936 review B1: slots 0, 1 and 2 (QueryInterface, AddRef and
    // Release) are guest-facing too, so a throw armed there must be contained
    // like on any other wired slot. Walk all three prefix slots of all 14
    // proxy families through their built table entries, with the unknown
    // throw on slot 2 and a std::exception on slots 0 and 1, and check E_FAIL,
    // the per-slot count, the family count and the running total.
    BlackwallResetContainedHostExceptionCount();
    BlackwallDisarmProxySlotThrow();
    uint64_t prefix_total = 0;
    for (uint32_t family = 0; family < D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT; ++family) {
        for (uint32_t slot = 0; slot < 3; ++slot) {
            void* handler = nullptr;
            SX_CHECK_EQ(BlackwallGetProxySlotHandler(family, slot, &handler), 0);
            SX_CHECK(handler != nullptr);
            const uint32_t mode = slot == 2 ? 2 : 1;
            SX_CHECK_EQ(BlackwallArmProxySlotThrow(family, slot, mode), 0);
            const intptr_t thrown = reinterpret_cast<SlotFn>(handler)(nullptr, 0, 0, 0);
            SX_CHECK_EQ(thrown, kGuestCallFailureHresult);
            SX_CHECK_EQ(static_cast<int32_t>(thrown), static_cast<int32_t>(0x80004005u));
            ++prefix_total;
            SX_CHECK_EQ(BlackwallProxySlotExceptionCount(family, slot), uint64_t{1});
            SX_CHECK_EQ(BlackwallGetGuestCallExceptionStats(&stats), 0);
            SX_CHECK_EQ(stats.Total, prefix_total);
            SX_CHECK_EQ(stats.ProxyFamilies[family], static_cast<uint64_t>(slot + 1));
            for (uint32_t site = 0; site < D3D12XBOX_GUEST_CALL_CALLBACK_SITE_COUNT; ++site) {
                SX_CHECK_EQ(stats.CallbackSites[site], uint64_t{0});
            }
            // A neighbour slot of the same family that stays disarmed is not
            // counted by this throw.
            SX_CHECK_EQ(BlackwallProxySlotExceptionCount(family, slot + 3), uint64_t{0});
            BlackwallDisarmProxySlotThrow();
        }
    }
    SX_CHECK_EQ(prefix_total, uint64_t{42});

    // The exported probe keeps the total counter alone: it does not count as a
    // callback call site or a proxy family.
    BlackwallResetContainedHostExceptionCount();
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{0});
    {
        auto throws = [](void*) -> intptr_t { throw std::runtime_error("injected"); };
        SX_CHECK_EQ(BlackwallRunGuestCallBoundary("ProbeOnlyStep", throws, nullptr),
                    kGuestCallFailureHresult);
    }
    SX_CHECK_EQ(BlackwallGetGuestCallExceptionStats(&stats), 0);
    SX_CHECK_EQ(stats.Total, uint64_t{1});
    for (uint32_t site = 0; site < D3D12XBOX_GUEST_CALL_CALLBACK_SITE_COUNT; ++site) {
        SX_CHECK_EQ(stats.CallbackSites[site], uint64_t{0});
    }
    for (uint32_t family = 0; family < D3D12XBOX_PROXY_VTABLE_FAMILY_COUNT; ++family) {
        SX_CHECK_EQ(stats.ProxyFamilies[family], uint64_t{0});
    }

    BlackwallResetContainedHostExceptionCount();
    SX_CHECK_EQ(BlackwallContainedHostExceptionCount(), uint64_t{0});
    SX_CHECK_EQ(BlackwallProxySlotExceptionCount(D3D12XBOX_PROXY_VTABLE_COMMAND_QUEUE, 14),
                uint64_t{0});
    SX_CHECK_EQ(BlackwallProxySlotExceptionCount(D3D12XBOX_PROXY_VTABLE_RESOURCE, 10),
                uint64_t{0});
    SX_CHECK_EQ(BlackwallProxySlotExceptionCount(D3D12XBOX_PROXY_VTABLE_DESCRIPTOR_HEAP, 8),
                uint64_t{0});
    return 0;
}

// Issue #832: the pipeline-cache description path counters export, device free.
// The reset zeroes every counter and a null stats pointer is refused.
int RunPipelineCacheDescStatsProbe() {
    SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(nullptr), -1);
    BlackwallResetPipelineCacheDescStats();
    D3D12XBOX_PIPELINE_CACHE_DESC_STATS stats{};
    SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&stats), 0);
    SX_CHECK_EQ(stats.Seen, uint64_t{0});
    SX_CHECK_EQ(stats.Created, uint64_t{0});
    SX_CHECK_EQ(stats.Refused, uint64_t{0});
    SX_CHECK_EQ(stats.DepthOnly, uint64_t{0});
    SX_CHECK_EQ(stats.StructBlocks, uint64_t{0});
    SX_CHECK_EQ(stats.DxilRefused, uint64_t{0});
    SX_CHECK_EQ(stats.DxilCallFailed, uint64_t{0});
    SX_CHECK_EQ(stats.DxilPolicyRefused, uint64_t{0});
    SX_CHECK_EQ(stats.DxilUnvalidated, uint64_t{0});
    SX_CHECK_EQ(stats.SigUnderbound, uint64_t{0});
    SX_CHECK_EQ(stats.SigCoverage, uint64_t{0});
    SX_CHECK_EQ(stats.ComCreated, uint64_t{0});
    SX_CHECK_EQ(stats.ComReused, uint64_t{0});
    SX_CHECK_EQ(stats.ComSwept, uint64_t{0});
    SX_CHECK_EQ(stats.ComCeilingRefused, uint64_t{0});
    SX_CHECK_EQ(stats.ComResident, uint64_t{0});
    // Issue #1225: the cache-desc record call count and record ceiling refusals.
    SX_CHECK_EQ(stats.ComRecordCalls, uint64_t{0});
    SX_CHECK_EQ(stats.ComRecordCeilingRefused, uint64_t{0});
    return 0;
}


#if defined(_WIN32)
// Issue #1226: the root-binding promotion wired into the bindless table path on
// live WARP devices. A one-register table is promoted to a root descriptor and
// a draw under that signature still renders; a multi-register table falls back
// to the descriptor table; and with the switch off no plan is built and the
// promotion counters stay zero.
int RunRootBindingPromotionWarpProbe() {
    std::string saved_switch;
    const char* existing = std::getenv("BLACKWALL_ROOT_BINDING_PROMOTION");
    const bool had_switch = existing != nullptr;
    if (had_switch) saved_switch = existing;
    _putenv_s("BLACKWALL_ROOT_BINDING_PROMOTION", "1");

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.PreferWarp = 1;
    uint64_t dev = 0;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &dev), 0);
    SX_CHECK(dev != 0);

    void* native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(dev, &native), 0);
    SX_CHECK(native != nullptr);
    auto* host_device = static_cast<ID3D12Device*>(native);

    // A buffer the one-register table names. Its bytes are not read by the
    // triangle shader; the draw only proves the promoted signature renders.
    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = 256;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buffer = nullptr;
    SX_CHECK(SUCCEEDED(host_device->CreateCommittedResource(
        &heap_props, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&buffer))));
    SX_CHECK(buffer != nullptr);
    const uint64_t buffer_va = buffer->GetGPUVirtualAddress();
    SX_CHECK(buffer_va != 0);
    SX_CHECK_EQ(D3D12XboxRegisterResourceRange(dev, buffer, buffer_va, 256), 0);

    D3D12XBOX_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = 4;
    heap_desc.ShaderVisible = 1;
    uint64_t view_heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(dev, &heap_desc, &view_heap), 0);

    std::vector<uint8_t> window(64, 0);
    {
        const uint32_t kind = 3u;  // constant buffer
        std::memcpy(window.data() + 0, &kind, 4);
        std::memcpy(window.data() + 8, &buffer_va, 8);
        const uint64_t size = 256ull;
        std::memcpy(window.data() + 16, &size, 8);
    }
    uint32_t staged = 0;
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    dev, view_heap, 0u, window.data(), 64u, 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 256u, &staged),
                0);
    SX_CHECK_EQ(staged, 1u);

    // One-register constant-buffer table: promoted to a root descriptor at its
    // own slot.
    D3D12XBOX_ROOT_PARAMETER_DESC one_table{};
    one_table.Kind = D3D12XBOX_ROOT_PARAMETER_KIND_TABLE;
    one_table.RangeType = D3D12XBOX_DESCRIPTOR_RANGE_CBV;
    one_table.HeapType = D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    one_table.ShaderRegister = 0;
    one_table.RegisterSpace = 0;
    one_table.BaseDescriptor = 0;
    one_table.NumDescriptors = 1;
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC sig_desc{};
    sig_desc.NumParameters = 1;
    sig_desc.Parameters = &one_table;
    uint64_t rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(dev, &sig_desc, &rs), 0);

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
    SX_CHECK(blackwall::CompileHlslToDxbc(vs_src, "main", "vs_5_0", vs_dxbc).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(ps_src, "main", "ps_5_0", ps_dxbc).ok());
    D3D12XBOX_GRAPHICS_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = rs;
    pso_desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
    pso_desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
    pso_desc.RtvFormat = 28u;
    uint64_t pso = 0;
    SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(dev, &pso_desc, &pso), 0);

    SX_CHECK_EQ(D3D12XboxSetRootTable(dev, rs, 0u, view_heap, 0u, 1u), 0);
    D3D12XBOX_ROOT_BINDING_STATS stats{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(dev, &stats), 0);
    SX_CHECK_EQ(stats.RootBindingsPromoted, uint64_t{1});
    SX_CHECK_EQ(stats.RootBindingsFallback, uint64_t{0});

    uint64_t first = 0, second = 0;
    SX_CHECK_EQ(D3D12XboxRenderWithPipelineState(dev, pso, 64u, 64u, 3u, nullptr, &first), 0);
    SX_CHECK_EQ(D3D12XboxRenderWithPipelineState(dev, pso, 64u, 64u, 3u, nullptr, &second), 0);
    SX_CHECK(first != 0);
    SX_CHECK_EQ(first, second);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(dev, &stats), 0);
    SX_CHECK(stats.DrawsApplied >= uint64_t{2});

    // A multi-register table is left unchanged on the descriptor-table path.
    D3D12XBOX_ROOT_PARAMETER_DESC two_table = one_table;
    two_table.NumDescriptors = 2;
    D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC two_desc{};
    two_desc.NumParameters = 1;
    two_desc.Parameters = &two_table;
    uint64_t rs_two = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(dev, &two_desc, &rs_two), 0);
    std::vector<uint8_t> window_two(128, 0);
    std::memcpy(window_two.data(), window.data(), window.size());
    std::memcpy(window_two.data() + 64, window.data(), window.size());
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    dev, view_heap, 0u, window_two.data(), 128u, 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 256u, &staged),
                0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(dev, rs_two, 0u, view_heap, 0u, 2u), 0);
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(dev, &stats), 0);
    SX_CHECK_EQ(stats.RootBindingsPromoted, uint64_t{1});
    SX_CHECK_EQ(stats.RootBindingsFallback, uint64_t{1});

    SX_CHECK_EQ(D3D12XboxDestroyPipelineState(dev, pso), 0);
    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(dev, rs), 0);
    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(dev, rs_two), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(dev, view_heap), 0);
    SX_CHECK_EQ(D3D12XboxUnregisterResourceRange(dev, buffer), 0);
    buffer->Release();
    host_device->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(dev), 0);

    // Switch off: no plan is built and both counters stay zero.
    _putenv_s("BLACKWALL_ROOT_BINDING_PROMOTION", "0");
    D3D12XBOX_CREATE_DEVICE_PARAMETERS off_params{};
    off_params.PreferWarp = 1;
    uint64_t off_dev = 0;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&off_params, &off_dev), 0);
    void* off_native = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(off_dev, &off_native), 0);
    auto* off_host = static_cast<ID3D12Device*>(off_native);
    ID3D12Resource* off_buffer = nullptr;
    SX_CHECK(SUCCEEDED(off_host->CreateCommittedResource(
        &heap_props, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&off_buffer))));
    const uint64_t off_va = off_buffer->GetGPUVirtualAddress();
    SX_CHECK_EQ(D3D12XboxRegisterResourceRange(off_dev, off_buffer, off_va, 256), 0);
    uint64_t off_heap = 0;
    SX_CHECK_EQ(D3D12XboxCreateDescriptorHeap(off_dev, &heap_desc, &off_heap), 0);
    std::memcpy(window.data() + 8, &off_va, 8);
    SX_CHECK_EQ(D3D12XboxStageConsoleDescriptorTable(
                    off_dev, off_heap, 0u, window.data(), 64u, 64u, 0u,
                    D3D12XBOX_CONSOLE_VIEW_BUFFER, 0u, 256u, &staged),
                0);
    uint64_t off_rs = 0;
    SX_CHECK_EQ(D3D12XboxCreateBindlessRootSignature(off_dev, &sig_desc, &off_rs), 0);
    SX_CHECK_EQ(D3D12XboxSetRootTable(off_dev, off_rs, 0u, off_heap, 0u, 1u), 0);
    D3D12XBOX_ROOT_BINDING_STATS off_stats{};
    SX_CHECK_EQ(D3D12XboxGetRootBindingStats(off_dev, &off_stats), 0);
    SX_CHECK_EQ(off_stats.RootBindingsPromoted, uint64_t{0});
    SX_CHECK_EQ(off_stats.RootBindingsFallback, uint64_t{0});
    SX_CHECK_EQ(D3D12XboxDestroyRootSignature(off_dev, off_rs), 0);
    SX_CHECK_EQ(D3D12XboxDestroyDescriptorHeap(off_dev, off_heap), 0);
    SX_CHECK_EQ(D3D12XboxUnregisterResourceRange(off_dev, off_buffer), 0);
    off_buffer->Release();
    off_host->Release();
    SX_CHECK_EQ(D3D12XboxDestroyDevice(off_dev), 0);

    if (had_switch) {
        _putenv_s("BLACKWALL_ROOT_BINDING_PROMOTION", saved_switch.c_str());
    } else {
        _putenv_s("BLACKWALL_ROOT_BINDING_PROMOTION", "");
    }

    std::cout << "[test_d3d12_xs_abi] #1226: one-register table promoted and drawn, "
                 "multi-register table fell back, and switch off kept counters zero\n";
    return 0;
}

// Issue #1223: a COM cache-record pipeline creation on a parity device is
// counted by the shim, and a removal published through the resource-creation
// latch carries the live COM cache-record counters into the removal snapshot.
int RunComCacheRecordRemovalSnapshotProbe() {
    std::string saved_ceiling;
    const char* existing = std::getenv("BLACKWALL_PIPELINE_CREATED_CEILING");
    const bool had_ceiling = existing != nullptr;
    if (had_ceiling) saved_ceiling = existing;
    _putenv_s("BLACKWALL_PIPELINE_CREATED_CEILING", "1");
    // The console COM proxies are what a real title is handed.
    std::string saved_real_title;
    const char* existing_real_title = std::getenv("BLACKWALL_REAL_TITLE");
    const bool had_real_title = existing_real_title != nullptr;
    if (had_real_title) saved_real_title = existing_real_title;
    _putenv_s("BLACKWALL_REAL_TITLE", "1");
    BlackwallResetPipelineCacheDescStats();
    blackwall::gpu::ResetDeviceRemovalState();

    void* device = nullptr;
    SX_CHECK_EQ(CreateParityDevice(0x20001u, &device), 0);
    SX_CHECK(device != nullptr);

    const std::string vs_src = R"(
        float4 main(uint vid : SV_VertexID) : SV_POSITION {
            float2 p[3] = { float2(0.0, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7) };
            return float4(p[vid], 0.0, 1.0);
        }
    )";
    const std::string ps_src = R"(
        float4 main() : SV_TARGET { return float4(1.0, 0.5, 0.25, 1.0); }
    )";
    std::vector<uint8_t> vs_dxbc, ps_dxbc;
    SX_CHECK(blackwall::CompileHlslToDxbc(vs_src, "main", "vs_5_0", vs_dxbc).ok());
    SX_CHECK(blackwall::CompileHlslToDxbc(ps_src, "main", "ps_5_0", ps_dxbc).ok());

    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants.ShaderRegister = 0;
    parameter.Constants.RegisterSpace = 0;
    parameter.Constants.Num32BitValues = 4;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &parameter;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* rs_blob = nullptr;
    ID3DBlob* rs_errors = nullptr;
    SX_CHECK(SUCCEEDED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                   &rs_blob, &rs_errors)));
    SX_CHECK(rs_blob != nullptr);
    constexpr int kDevCreateRootSignature = 16;
    constexpr int kDevCreateGraphicsPipelineState = 10;
    void* root_signature = nullptr;
    const intptr_t rs_hr =
        CallSlot(device, kDevCreateRootSignature, uintptr_t{0}, rs_blob->GetBufferPointer(),
                 rs_blob->GetBufferSize(), static_cast<void*>(nullptr), &root_signature);
    rs_blob->Release();
    if (rs_errors != nullptr) rs_errors->Release();
    SX_CHECK_EQ(rs_hr, intptr_t{0});
    SX_CHECK(root_signature != nullptr);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
    pso_desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
    pso_desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;
    void* pso = nullptr;
    SX_CHECK_EQ(CallSlot(device, kDevCreateGraphicsPipelineState, &pso_desc,
                         static_cast<void*>(nullptr), &pso),
                intptr_t{0});
    SX_CHECK(pso != nullptr);

    D3D12XBOX_PIPELINE_CACHE_DESC_STATS com_stats{};
    SX_CHECK_EQ(BlackwallGetPipelineCacheDescStats(&com_stats), 0);
    SX_CHECK_EQ(com_stats.ComCreated, uint64_t{1});
    SX_CHECK_EQ(com_stats.ComResident, uint64_t{1});
    SX_CHECK_EQ(com_stats.ComReused, uint64_t{0});
    SX_CHECK_EQ(com_stats.ComSwept, uint64_t{0});
    SX_CHECK_EQ(com_stats.ComCeilingRefused, uint64_t{0});

    SX_CHECK_EQ(D3D12XboxNoteResourceCreateFailure(
                    "CreateCommittedResource", static_cast<int32_t>(0x887A0005u),
                    static_cast<int32_t>(0x887A0005u)),
                0);
    blackwall::gpu::DeviceRemovalStateFixed removal;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&removal);
    SX_CHECK(removal.readable);
    SX_CHECK(removal.removed);
    SX_CHECK_EQ(removal.snapshot.com_created, uint64_t{1});
    SX_CHECK_EQ(removal.snapshot.com_reused, uint64_t{0});
    SX_CHECK_EQ(removal.snapshot.com_resident, uint64_t{1});
    SX_CHECK_EQ(removal.snapshot.com_swept, uint64_t{0});
    SX_CHECK_EQ(removal.snapshot.com_ceiling_refused, uint64_t{0});

    CallSlot(pso, kRelease);
    CallSlot(root_signature, kRelease);
    CallSlot(device, kRelease);
    blackwall::gpu::ResetDeviceRemovalState();
    BlackwallResetPipelineCacheDescStats();
    if (had_ceiling) {
        _putenv_s("BLACKWALL_PIPELINE_CREATED_CEILING", saved_ceiling.c_str());
    } else {
        _putenv_s("BLACKWALL_PIPELINE_CREATED_CEILING", "");
    }
    if (had_real_title) {
        _putenv_s("BLACKWALL_REAL_TITLE", saved_real_title.c_str());
    } else {
        _putenv_s("BLACKWALL_REAL_TITLE", "");
    }
    return 0;
}
#endif

// Issue #1227: the device-free screenshot formatter. The readback-to-image
// conversion keeps the bottom-up BMP order, the cap refuses an oversize image
// before any pixel is copied and an unsupported pixel format names its
// refusal.
int RunXDisplayCaptureFormatterProbe() {
    using namespace blackwall::gpu::capture;
    // Two rows of two RGBA pixels: top row red, green; bottom row blue, white.
    const std::uint8_t rgba[16] = {
        255, 0, 0, 255, 0, 255, 0, 255,
        0, 0, 255, 255, 255, 255, 255, 255,
    };
    ScreenshotFormatRequest request;
    request.width = 2;
    request.height = 2;
    request.row_pitch = 8;
    request.format = ScreenshotPixelFormat::kRgba8;
    std::vector<std::uint8_t> image;
    SX_CHECK(FormatScreenshotBmp(rgba, sizeof(rgba), request, &image) == ScreenshotStatus::kOk);
    SX_CHECK_EQ(image.size(), std::size_t{54} + 8u * 2u);
    SX_CHECK(image[0] == 'B' && image[1] == 'M');
    // Bottom-up BMP: row 0 is the bottom row (blue, white), BGR order.
    SX_CHECK(image[54] == 255 && image[55] == 0 && image[56] == 0);
    SX_CHECK(image[57] == 255 && image[58] == 255 && image[59] == 255);
    SX_CHECK(image[62] == 0 && image[63] == 0 && image[64] == 255);
    SX_CHECK(image[65] == 0 && image[66] == 255 && image[67] == 0);

    // The same pixels as BGRA keep their channel order.
    const std::uint8_t bgra[16] = {
        0, 0, 255, 255, 0, 255, 0, 255,
        255, 0, 0, 255, 255, 255, 255, 255,
    };
    request.format = ScreenshotPixelFormat::kBgra8;
    SX_CHECK(FormatScreenshotBmp(bgra, sizeof(bgra), request, &image) == ScreenshotStatus::kOk);
    SX_CHECK(image[54] == 255 && image[55] == 0 && image[56] == 0);

    // A cap below the image size refuses before copying anything.
    request.format = ScreenshotPixelFormat::kRgba8;
    request.max_image_bytes = 60;
    SX_CHECK(FormatScreenshotBmp(rgba, sizeof(rgba), request, &image) ==
             ScreenshotStatus::kOversize);
    SX_CHECK(image.empty());
    request.max_image_bytes = kScreenshotMaxImageBytes;

    // An unsupported format and an unreadable readback have their own names.
    request.format = ScreenshotPixelFormat::kUnsupported;
    SX_CHECK(FormatScreenshotBmp(rgba, sizeof(rgba), request, &image) ==
             ScreenshotStatus::kUnsupportedFormat);
    request.format = ScreenshotPixelFormat::kRgba8;
    SX_CHECK(FormatScreenshotBmp(nullptr, 0, request, &image) ==
             ScreenshotStatus::kInvalidReadback);
    SX_CHECK(FormatScreenshotBmp(rgba, 4, request, &image) == ScreenshotStatus::kInvalidReadback);

    // Very large dimensions cross the cap on the arithmetic alone.
    ScreenshotFormatRequest huge;
    huge.width = 65536;
    huge.height = 65536;
    huge.row_pitch = 65536u * 4u;
    huge.format = ScreenshotPixelFormat::kRgba8;
    SX_CHECK(FormatScreenshotBmp(rgba, sizeof(rgba), huge, &image) == ScreenshotStatus::kOversize);

    ScreenshotRecord record;
    record.image_name = "capture.bmp";
    record.width = 2;
    record.height = 2;
    record.pixel_format = std::string(ScreenshotPixelFormatName(ScreenshotPixelFormat::kRgba8));
    record.image_bytes = 70;
    record.frame = 3;
    const std::string text = FormatScreenshotRecord(record);
    SX_CHECK(text.find("blackwall-xdisplay-capture v1") != std::string::npos);
    SX_CHECK(text.find("image=capture.bmp") != std::string::npos);
    SX_CHECK(text.find("width=2") != std::string::npos);
    SX_CHECK(text.find("frame=3") != std::string::npos);
    SX_CHECK(text.size() <= kScreenshotRecordMaxBytes);
    SX_CHECK(std::string(ScreenshotStatusName(ScreenshotStatus::kNoSwapchain)) == "no-swapchain-yet");
    SX_CHECK(std::string(ScreenshotStatusName(ScreenshotStatus::kOversize)) == "oversize");
    SX_CHECK(std::string(ScreenshotStatusName(ScreenshotStatus::kUnsupportedFormat)) ==
             "unsupported-format");
    return 0;
}

#if defined(_WIN32)
// Issue #1227: the WARP present path and a capture request. With no swap chain
// yet the bridge refuses with a named reason and writes nothing; after one
// presented frame the Capture request writes one image and one capture record
// beside the frame log and answers the written image path.
int RunXDisplayCaptureWarpProbe() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("blackwall_xdisplay_capture_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    SX_CHECK(std::filesystem::create_directories(dir, ec));

    char* previous_path = nullptr;
    size_t previous_len = 0;
    _dupenv_s(&previous_path, &previous_len, "BLACKWALL_FRAME_LOG_PATH");
    std::string saved_path = previous_path ? previous_path : "";
    const bool had_path = previous_path != nullptr;
    std::free(previous_path);
    const std::filesystem::path frame_log = dir / "frame-log.txt";
    SX_CHECK(_putenv_s("BLACKWALL_FRAME_LOG_PATH", frame_log.string().c_str()) == 0);

    const auto count_files = [&]() -> size_t {
        size_t files = 0;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (entry.is_regular_file(ec)) ++files;
        }
        return files;
    };
    const auto capture = [&](const char* name, std::string* path, std::string* reason) -> int32_t {
        char path_buffer[1024] = {};
        char reason_buffer[128] = {};
        size_t used = 0;
        const int32_t status = BlackwallXDisplayCapture(name, path_buffer, sizeof(path_buffer), &used,
                                                       reason_buffer, sizeof(reason_buffer));
        if (path) path->assign(path_buffer, used);
        if (reason) *reason = reason_buffer;
        return status;
    };

    // No swap chain yet: a named refusal and zero written files.
    std::string path;
    std::string reason;
    SX_CHECK_EQ(capture("before-present", &path, &reason),
                static_cast<int32_t>(blackwall::gpu::capture::ScreenshotStatus::kNoSwapchain));
    SX_CHECK(reason == "no-swapchain-yet");
    SX_CHECK(path.empty());
    SX_CHECK_EQ(count_files(), std::size_t{0});

    // Issue #1207: a fresh swapchain outcome page before the present path runs.
    blackwall::gpu::ResetSwapchainOutcome();
    blackwall::gpu::SwapchainOutcomeFixed chain_before;
    blackwall::gpu::ReadSwapchainOutcomeFixed(&chain_before);
    SX_CHECK(chain_before.readable);
    SX_CHECK(!chain_before.attempted);

    uint64_t capture_device_handle = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS capture_params{};
    capture_params.Version = 1;
    capture_params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&capture_params, &capture_device_handle), 0);
    void* device = nullptr;
    SX_CHECK_EQ(D3D12XboxCreateGuestDevice(capture_device_handle, &device), 0);
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandQueue, &queue_desc,
                        static_cast<void*>(nullptr), &queue)));
    void* allocator = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandAllocator,
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                        static_cast<void*>(nullptr), &allocator)));
    void* list = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommandList, uintptr_t{0},
                        uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list)));
    void* fence = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateFence, uintptr_t{0}, uintptr_t{0},
                        static_cast<void*>(nullptr), &fence)));

    constexpr UINT kCaptureWidth = 64;
    constexpr UINT kCaptureHeight = 64;
    D3D12_RESOURCE_DESC texture_desc{};
    texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture_desc.Width = kCaptureWidth;
    texture_desc.Height = kCaptureHeight;
    texture_desc.DepthOrArraySize = 1;
    texture_desc.MipLevels = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    void* source_texture = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateCommittedResource, &heap_props, uintptr_t{0},
                        &texture_desc, uintptr_t{D3D12_RESOURCE_STATE_RENDER_TARGET},
                        static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                        &source_texture)));
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    ASSERT_OK((CallSlot(device, kDevCreateDescriptorHeap, &rtv_heap_desc,
                        static_cast<void*>(nullptr), &rtv_heap)));
    const uintptr_t rtv = static_cast<uintptr_t>(CallSlot(rtv_heap, kF43HeapCpuStart));
    ASSERT_OK((CallSlot(device, kDevCreateRenderTargetView, source_texture,
                        static_cast<void*>(nullptr), rtv)));
    const float clear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    CallSlot(list, kF43ListClearRenderTargetView, rtv, clear, uintptr_t{0},
             static_cast<void*>(nullptr));
    ASSERT_OK((CallSlot(list, kF43ListClose)));
    void* lists[] = {list};
    ASSERT_OK((CallSlot(queue, kF43QueueExecuteCommandLists, uintptr_t{1}, lists,
                        uintptr_t{0})));
    // The synthetic guest device's queue is the later SDK layout, where Signal
    // sits two slots after the old position (see test_live_frame_capture).
    ASSERT_OK((CallSlot(queue, 16, fence, uintptr_t{1}, uintptr_t{0})));
    for (int spins = 0; static_cast<uint64_t>(CallSlot(fence, kF43FenceGetCompletedValue)) < 1u;
         ++spins) {
        SX_CHECK(spins < 20000);
        Sleep(1);
    }

    // Present the cleared texture through the guest queue's PresentX path.
    uint64_t plane_words[3] = {1, 1, reinterpret_cast<uint64_t>(source_texture)};
    // This guest device's queue is the later SDK table, whose PresentX sits at
    // slot 32 (the earlier table has it at slot 30).
    const intptr_t present_hr =
        CallSlot(queue, 32, uintptr_t{1}, reinterpret_cast<uintptr_t>(plane_words), uintptr_t{0});
    SX_CHECK_EQ(present_hr, intptr_t{0});

    // Issue #1207: the live present path published the created swapchain with
    // its size and format and noted the first present attempt.
    blackwall::gpu::SwapchainOutcomeFixed chain;
    blackwall::gpu::ReadSwapchainOutcomeFixed(&chain);
    SX_CHECK(chain.readable);
    SX_CHECK(chain.attempted);
    SX_CHECK(chain.created);
    SX_CHECK_EQ(std::string(blackwall::gpu::SwapchainCreateOutcomeToken(chain.result)),
                std::string("ok"));
    SX_CHECK_EQ(chain.width, static_cast<uint32_t>(kCaptureWidth));
    SX_CHECK_EQ(chain.height, static_cast<uint32_t>(kCaptureHeight));
    SX_CHECK_EQ(chain.format, static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM));
    SX_CHECK(chain.present_attempted);

    SX_CHECK_EQ(capture("warp-probe", &path, &reason), 0);
    SX_CHECK(reason == "ok");
    SX_CHECK(!path.empty());
    const std::filesystem::path image_path(path);
    const std::filesystem::path record_path = image_path.parent_path() / "warp-probe.capture.txt";
    SX_CHECK(std::filesystem::exists(image_path));
    SX_CHECK(std::filesystem::exists(record_path));
    SX_CHECK_EQ(count_files(), std::size_t{2});
    SX_CHECK(image_path.parent_path() == dir);

    std::ifstream image_in(image_path, std::ios::binary);
    std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(image_in)),
                                    std::istreambuf_iterator<char>());
    SX_CHECK(image.size() > 54u);
    SX_CHECK(image[0] == 'B' && image[1] == 'M');
    // The clear colour is in the bottom row: BGR (191, 128, 64) +/- 2.
    SX_CHECK(std::abs(static_cast<int>(image[54]) - 191) <= 2);
    SX_CHECK(std::abs(static_cast<int>(image[55]) - 128) <= 2);
    SX_CHECK(std::abs(static_cast<int>(image[56]) - 64) <= 2);
    std::ifstream record_in(record_path, std::ios::binary);
    const std::string record_text((std::istreambuf_iterator<char>(record_in)),
                                  std::istreambuf_iterator<char>());
    SX_CHECK(record_text.find("image=warp-probe.bmp") != std::string::npos);
    SX_CHECK(record_text.find("width=64") != std::string::npos);
    SX_CHECK(record_text.find("height=64") != std::string::npos);
    SX_CHECK(record_text.find("format=R8G8B8A8_UNORM") != std::string::npos);

    CallSlot(source_texture, kRelease);
    CallSlot(rtv_heap, kRelease);
    CallSlot(fence, kRelease);
    CallSlot(list, kRelease);
    CallSlot(allocator, kRelease);
    CallSlot(queue, kRelease);
    CallSlot(device, kRelease);
    SX_CHECK_EQ(D3D12XboxDestroyDevice(capture_device_handle), 0);

    if (had_path) {
        _putenv_s("BLACKWALL_FRAME_LOG_PATH", saved_path.c_str());
    } else {
        _putenv_s("BLACKWALL_FRAME_LOG_PATH", "");
    }
    std::filesystem::remove_all(dir, ec);
    return 0;
}
#endif

int main() {
    // Issue #830: the device-free guest-call exception boundary probe runs
    // before any device exists.
    if (RunGuestCallExceptionBoundaryProbe() != 0) return 1;
    // Issue #936: the device-free proxy slot exception boundary probe.
    if (RunProxySlotExceptionBoundaryProbe() != 0) return 1;
    // Issue #1227: the device-free screenshot formatter probe.
    if (RunXDisplayCaptureFormatterProbe() != 0) return 1;
    // Issue #832: the device-free pipeline-cache description counter probe.
    if (RunPipelineCacheDescStatsProbe() != 0) return 1;
    // Issue #846: the command-allocator fallback split, before the parity device
    // is created.
#if defined(_WIN32)
    if (RunCommandAllocatorFallbackProbe() != 0) return 1;
#endif
    // Issue #833: the device-free console sampler slot plan and guard run
    // before any device exists.
    if (RunConsoleSamplerSlotDecodeDeviceFree() != 0) return 1;
    // Issue #1103: the device-free refused-handle stats field and getter.
    if (RunDescriptorHandleRefusalProbe() != 0) return 1;
    // Issue #1194: the device-free resource-creation removal latch probe.
    if (RunResourceCreateRemovalLatchProbe() != 0) return 1;

    // 1. Direct PC D3D12 creation via D3D12XboxCreateDevice + root signature serialization
#if defined(_WIN32)
    {
        D3D12XboxSetProcessDebugFlags(D3D12XBOX_PROCESS_DEBUG_FLAG_NONE);
        SX_CHECK_EQ(D3D12XboxGetProcessDebugFlags(), 0u);

        // What a title passes before it creates its device.
        D3D12XS_VIRTUAL_MEMORY_CONFIG vm{};
        vm.Option = 0xFFFFFFFFu;
        vm.Result0 = vm.Result1 = ~0ull;
        SX_CHECK(D3D12ConfigureVirtualMemoryX(&vm) >= 0);
        SX_CHECK(vm.Result0 == 0 && vm.Result1 == 0);
        SX_CHECK_EQ(D3D12ConfigureVirtualMemoryX(nullptr), static_cast<int32_t>(0x80070057u));
        vm.Flags = 2;
        SX_CHECK_EQ(D3D12ConfigureVirtualMemoryX(&vm), static_cast<int32_t>(0x80070057u));
        vm.Flags = 1;
        vm.SizeIn4MbUnits = 34;
        SX_CHECK_EQ(D3D12ConfigureVirtualMemoryX(&vm), static_cast<int32_t>(0x80070057u));

        // The interface id is a data export; a title's import slot holds its address.
        const void* iid = reinterpret_cast<const void*>(
            GetProcAddress(GetModuleHandleA("d3d12_xs.dll"), "IID_ID3D12Device"));
        SX_CHECK(iid != nullptr);
        SX_CHECK(std::memcmp(iid, &__uuidof(ID3D12Device), 16) == 0);

        D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.Version = 1;
        params.PreferWarp = 1;
        ID3D12Device* raw_dev = nullptr;
        const int32_t hr = D3D12XboxCreateDevice(nullptr, &params, &__uuidof(ID3D12Device),
                                                 reinterpret_cast<void**>(&raw_dev));
        SX_CHECK(hr >= 0);
        SX_CHECK(raw_dev != nullptr);

        // Verify we can create a real ID3D12CommandQueue on the returned PC D3D12 device
        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;
        SX_CHECK(SUCCEEDED(raw_dev->CreateCommandQueue(&qdesc, __uuidof(ID3D12CommandQueue),
                                                       reinterpret_cast<void**>(&queue))));
        SX_CHECK(queue != nullptr);

        // Serialize + deserialize a root signature through d3d12_xs.dll
        D3D12_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob* blob = nullptr;
        ID3DBlob* err_blob = nullptr;
        SX_CHECK(D3D12XsSerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                               reinterpret_cast<void**>(&blob),
                                               reinterpret_cast<void**>(&err_blob)) >= 0);
        SX_CHECK(blob != nullptr);
        SX_CHECK(blob->GetBufferSize() > 0);

        ID3D12RootSignatureDeserializer* deser = nullptr;
        SX_CHECK(D3D12XsCreateRootSignatureDeserializer(
                     blob->GetBufferPointer(), blob->GetBufferSize(),
                     &__uuidof(ID3D12RootSignatureDeserializer),
                     reinterpret_cast<void**>(&deser)) >= 0);
        SX_CHECK(deser != nullptr);
        SX_CHECK(deser->GetRootSignatureDesc() != nullptr);

        deser->Release();
        blob->Release();
        if (err_blob) err_blob->Release();
        queue->Release();
        raw_dev->Release();
    }
#endif

    // 2. Scarlett handle-based device, native device extraction, resource allocation, frame pipeline
    uint64_t dev = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&params, &dev), 0);
    SX_CHECK(dev != 0);

    // Null & invalid handle checks
    SX_CHECK(D3D12XboxQueryCapabilities(dev, nullptr) != 0);
    SX_CHECK(D3D12XboxQueryRaytracingCapabilities(0xDEADBEEFull, nullptr) != 0);

    D3D12XBOX_RAYTRACING_CAPABILITIES rt_caps{};
    SX_CHECK_EQ(D3D12XboxQueryRaytracingCapabilities(dev, &rt_caps), 0);
    SX_CHECK(rt_caps.ActiveBackend == D3D12XBOX_RT_BACKEND_HARDWARE_DXR ||
             rt_caps.ActiveBackend == D3D12XBOX_RT_BACKEND_SOFTWARE_BVH);
    SX_CHECK(rt_caps.MaxRecursionDepth == 31);
    SX_CHECK(std::strlen(rt_caps.AdapterName) > 0);

    // Resource allocation info via real ID3D12Device::GetResourceAllocationInfo
    uint64_t alloc_size = 0;
    uint64_t alloc_align = 0;
    SX_CHECK_EQ(D3D12XboxGetResourceAllocationInfo(dev, 1920, 1080, 28 /* R8G8B8A8_UNORM */,
                                                   &alloc_size, &alloc_align), 0);
    SX_CHECK(alloc_size >= 1920ull * 1080ull * 4ull);
    SX_CHECK(alloc_align >= 65536ull);

    // Frame interval, schedule frame event, WaitFrameEventXEx, PresentX, stats, Suspend/Resume
    SX_CHECK_EQ(D3D12XboxSetFrameIntervalX(dev, D3D12XBOX_FRAME_INTERVAL_120_HZ, 0), 0);

#if defined(_WIN32)
    HANDLE frame_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SX_CHECK(frame_ev != nullptr);
    SX_CHECK_EQ(D3D12XboxScheduleFrameEventX(dev, D3D12XBOX_FRAME_EVENT_ORIGIN, 0, frame_ev), 0);

    ID3D12Device* native_dev = nullptr;
    SX_CHECK_EQ(D3D12XboxGetNativeDevice(dev, reinterpret_cast<void**>(&native_dev)), 0);
    SX_CHECK(native_dev != nullptr);

    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    SX_CHECK(SUCCEEDED(native_dev->CreateCommandQueue(&qdesc, __uuidof(ID3D12CommandQueue),
                                                      reinterpret_cast<void**>(&queue))));
#endif

    D3D12XBOX_FRAME_PIPELINE_TOKEN tok1 = 0;
    SX_CHECK_EQ(D3D12XboxWaitFrameEventXEx(dev, D3D12XBOX_FRAME_EVENT_ORIGIN, 100, &tok1), 0);
    SX_CHECK_EQ(tok1, 1ull);
#if defined(_WIN32)
    // Issue #762: the scheduled frame event is signaled from the pacer when the
    // frame origin slot opens, not before the wait.
    SX_CHECK_EQ(WaitForSingleObject(frame_ev, 1000), WAIT_OBJECT_0);
    CloseHandle(frame_ev);
#endif

    D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
    plane.Token = tok1;
    plane.Width = 1280;
    plane.Height = 720;

    D3D12XBOX_PRESENT_PARAMETERS present_params{};
    present_params.Token = tok1;
    present_params.PlaneCount = 1;
    present_params.Flags = D3D12XBOX_PRESENT_FLAG_IMMEDIATE;
    present_params.Planes = &plane;
#if defined(_WIN32)
    present_params.CommandQueue = queue;
#endif
    SX_CHECK_EQ(D3D12XboxPresentXParams(dev, &present_params), 0);

    D3D12XBOX_FRAME_STATISTICS stats{};
    SX_CHECK_EQ(D3D12XboxGetFrameStatisticsX(dev, &stats), 0);
    SX_CHECK_EQ(stats.PresentedFrameCount, 1ull);
    SX_CHECK_EQ(stats.LastPresentedToken, 1ull);
    SX_CHECK_EQ(stats.LastIssuedToken, 1ull);
    SX_CHECK_EQ(stats.IntervalHz, 120u);
    SX_CHECK_EQ(stats.Suspended, 0u);

    // Issue #762: a wait whose timeout is shorter than the frame slot returns
    // the documented timeout result and leaves the token and last issued token
    // untouched. A 200 ms interval gives the 1 ms wait a slot far ahead of it.
    SX_CHECK_EQ(D3D12XboxSetFrameIntervalX(dev, 200000u, 0x5u), 0);
    D3D12XBOX_FRAME_PIPELINE_TOKEN anchor_tok = 0;
    SX_CHECK_EQ(D3D12XboxWaitFrameEventXEx(dev, D3D12XBOX_FRAME_EVENT_ORIGIN, 1000, &anchor_tok), 0);
    SX_CHECK_EQ(anchor_tok, 2ull);
    plane.Token = anchor_tok;
    present_params.Token = anchor_tok;
    SX_CHECK_EQ(D3D12XboxPresentXParams(dev, &present_params), 0);
    D3D12XBOX_FRAME_PIPELINE_TOKEN timeout_tok = 0xDEADBEEFull;
    SX_CHECK_EQ(D3D12XboxWaitFrameEventXEx(dev, D3D12XBOX_FRAME_EVENT_ORIGIN, 1, &timeout_tok),
                static_cast<int32_t>(0x80070102u));
    SX_CHECK_EQ(timeout_tok, 0xDEADBEEFull);
    D3D12XBOX_FRAME_STATISTICS timeout_stats{};
    SX_CHECK_EQ(D3D12XboxGetFrameStatisticsX(dev, &timeout_stats), 0);
    SX_CHECK_EQ(timeout_stats.LastIssuedToken, 2ull);
    SX_CHECK_EQ(D3D12XboxSetFrameIntervalX(dev, 4u, 0u), 0);

    // Suspend rejects PresentX until resumed
    SX_CHECK_EQ(D3D12XboxSuspendX(dev, 0), 0);
    SX_CHECK(D3D12XboxPresentXParams(dev, &present_params) != 0);
    SX_CHECK_EQ(D3D12XboxResumeX(dev), 0);
    SX_CHECK_EQ(D3D12XboxPresentXParams(dev, &present_params), 0);

#if defined(_WIN32)
    queue->Release();
    native_dev->Release();
#endif

    // 3. DXR Acceleration Structure translation via d3d12_xs.dll
    D3D12XBOX_RT_AS_INPUTS pre_in{};
    pre_in.Type = D3D12XBOX_AS_TYPE_BOTTOM_LEVEL;
    pre_in.Flags = D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE | D3D12XBOX_AS_BUILD_FLAG_PREFER_FAST_TRACE;
    pre_in.NumDescs = 2;
    D3D12XBOX_RT_AS_PREBUILD_INFO pre_info{};
    SX_CHECK_EQ(D3D12XboxGetRaytracingAccelerationStructurePrebuildInfo(dev, &pre_in, &pre_info), 0);
    SX_CHECK(pre_info.ResultDataMaxSizeInBytes > 0);
    SX_CHECK(pre_info.ScratchDataSizeInBytes > 0);
    SX_CHECK(pre_info.UpdateScratchDataSizeInBytes > 0);

    SCARLETT_BVH_TRIANGLE tris[2] = {
        MakeTri(2.0f, 1.0f, 0.2f, 0.2f),
        MakeTri(4.0f, 0.2f, 0.4f, 1.0f),
    };
    D3D12XBOX_RT_AS_BUILD_DESC blas_desc{};
    blas_desc.Inputs = pre_in;
    blas_desc.Triangles = tris;
    uint64_t dxr_blas = 0;
    SX_CHECK_EQ(D3D12XboxBuildRaytracingAccelerationStructure(dev, &blas_desc, &dxr_blas), 0);
    SX_CHECK(dxr_blas != 0);

    D3D12XBOX_RT_AS_BUILD_DESC tlas_desc{};
    tlas_desc.Inputs.Type = D3D12XBOX_AS_TYPE_TOP_LEVEL;
    tlas_desc.Inputs.Flags = D3D12XBOX_AS_BUILD_FLAG_PREFER_FAST_TRACE;
    tlas_desc.Inputs.NumDescs = 1;
    tlas_desc.BlasHandles = &dxr_blas;
    uint64_t dxr_tlas = 0;
    SX_CHECK_EQ(D3D12XboxBuildRaytracingAccelerationStructure(dev, &tlas_desc, &dxr_tlas), 0);
    SX_CHECK(dxr_tlas != 0);

    SX_CHECK_EQ(D3D12XboxDestroyRaytracingAccelerationStructure(dev, dxr_tlas), 0);
    SX_CHECK_EQ(D3D12XboxDestroyRaytracingAccelerationStructure(dev, dxr_blas), 0);
    SX_CHECK(D3D12XboxDestroyRaytracingAccelerationStructure(dev, dxr_blas) != 0);

#if defined(_WIN32)
    // Issue #832: the handle path accepts a graphics state with no pixel
    // module as the standard depth-only shape, skips the pixel-stage lift and
    // the VS-PS linkage repair, and still refuses a state with no vertex stage.
    // A state with both stages keeps its existing shape and build.
    {
        // A pipeline book directory, armed before the first recorded handle
        // state, so the depth-only state's book line is checked beside the
        // two-stage one and both are driven through the offline warm-up and the
        // in-run preload.
        const std::filesystem::path book_dir =
            std::filesystem::path(BLACKWALL_BINARY_DIR) /
            ("bw-pr878-book-" + std::to_string(GetCurrentProcessId()));
        std::error_code book_ec;
        std::filesystem::remove_all(book_dir, book_ec);
        SX_CHECK(std::filesystem::create_directories(book_dir, book_ec));
        SX_CHECK(_putenv_s("BLACKWALL_PIPELINE_WARMUP", "0") == 0);
        SX_CHECK(_putenv_s("BLACKWALL_PIPELINE_BOOK", book_dir.string().c_str()) == 0);

        const char* const vs_source =
            "float4 main(uint id : SV_VertexID) : SV_Position {"
            " return float4((float)id, 0.0f, 0.0f, 1.0f); }";
        const char* const ps_source =
            "float4 main(float4 p : SV_Position) : SV_Target0 {"
            " return float4(1.0f, 0.0f, 0.0f, 1.0f); }";
        ID3DBlob* vs_blob = nullptr;
        ID3DBlob* ps_blob = nullptr;
        ID3DBlob* errors = nullptr;
        SX_CHECK(SUCCEEDED(D3DCompile(vs_source, std::strlen(vs_source), "bw_depth_vs.hlsl",
                                      nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs_blob,
                                      &errors)));
        if (errors) {
            errors->Release();
            errors = nullptr;
        }
        SX_CHECK(vs_blob != nullptr);
        SX_CHECK(SUCCEEDED(D3DCompile(ps_source, std::strlen(ps_source), "bw_depth_ps.hlsl",
                                      nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_blob,
                                      &errors)));
        if (errors) {
            errors->Release();
            errors = nullptr;
        }
        SX_CHECK(ps_blob != nullptr);

        D3D12XBOX_ROOT_SIGNATURE_DESC root_desc{};
        uint64_t root = 0;
        SX_CHECK_EQ(D3D12XboxCreateRootSignature(dev, &root_desc, &root), 0);

        D3D12XBOX_GRAPHICS_PSO_DESC depth_only{};
        depth_only.RootSignatureHandle = root;
        depth_only.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
        depth_only.PS = {nullptr, 0};
        depth_only.RtvFormat = 0;
        uint64_t depth_only_pso = 0;
        const int32_t depth_only_hr =
            D3D12XboxCreateGraphicsPipelineState(dev, &depth_only, &depth_only_pso);
        SX_CHECK_EQ(depth_only_hr, 0);
        SX_CHECK(depth_only_pso != 0);
        SX_CHECK_EQ(D3D12XboxDestroyPipelineState(dev, depth_only_pso), 0);

        D3D12XBOX_GRAPHICS_PSO_DESC no_vertex{};
        no_vertex.RootSignatureHandle = root;
        no_vertex.VS = {nullptr, 0};
        no_vertex.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
        uint64_t no_vertex_pso = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(dev, &no_vertex, &no_vertex_pso), -1);
        SX_CHECK_EQ(no_vertex_pso, uint64_t{0});

        D3D12XBOX_GRAPHICS_PSO_DESC both{};
        both.RootSignatureHandle = root;
        both.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
        both.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
        both.RtvFormat = 28;
        uint64_t both_pso = 0;
        SX_CHECK_EQ(D3D12XboxCreateGraphicsPipelineState(dev, &both, &both_pso), 0);
        SX_CHECK(both_pso != 0);
        SX_CHECK_EQ(D3D12XboxDestroyPipelineState(dev, both_pso), 0);

        // Issue #832 fix: the depth-only book record names no pixel shader with
        // digest 0 and an empty blob name, writes no zero-byte blob and never
        // records the empty-buffer hash; the two-stage record keeps both blobs.
        const std::filesystem::path book_path =
            book_dir / std::string(blackwall::gpu::kPipelineBookFileName);
        const std::vector<blackwall::gpu::PipelineBookEntry> book =
            blackwall::gpu::ReadPipelineBook(book_path.string());
        SX_CHECK_EQ(book.size(), size_t{2});
        const blackwall::gpu::PipelineBookEntry* depth_entry = nullptr;
        const blackwall::gpu::PipelineBookEntry* both_entry = nullptr;
        for (const blackwall::gpu::PipelineBookEntry& entry : book) {
            if (entry.ps_digest == 0) {
                depth_entry = &entry;
            } else {
                both_entry = &entry;
            }
        }
        SX_CHECK(depth_entry != nullptr);
        SX_CHECK(both_entry != nullptr);
        SX_CHECK(depth_entry->vs_digest != 0);
        SX_CHECK(!depth_entry->vs_blob.empty());
        SX_CHECK(depth_entry->ps_digest == 0);
        SX_CHECK(depth_entry->ps_blob.empty());
        SX_CHECK(both_entry->vs_digest != 0);
        SX_CHECK(!both_entry->vs_blob.empty());
        SX_CHECK(both_entry->ps_digest != 0);
        SX_CHECK(!both_entry->ps_blob.empty());
        SX_CHECK(std::filesystem::exists(book_dir / depth_entry->vs_blob, book_ec));
        SX_CHECK(std::filesystem::file_size(book_dir / depth_entry->vs_blob, book_ec) > 0);
        SX_CHECK(std::filesystem::exists(book_dir / both_entry->vs_blob, book_ec));
        SX_CHECK(std::filesystem::exists(book_dir / both_entry->ps_blob, book_ec));
        SX_CHECK(std::filesystem::file_size(book_dir / both_entry->ps_blob, book_ec) > 0);
        SX_CHECK(!std::filesystem::exists(
            book_dir / blackwall::gpu::PipelineBookShaderBlobName(0xcbf29ce484222325ull),
            book_ec));
        {
            std::ifstream in(book_path);
            SX_CHECK(in.good());
            const std::string text((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            SX_CHECK(text.find("cbf29ce484222325") == std::string::npos);
            SX_CHECK(text.find("\"ps\":\"0000000000000000\"") != std::string::npos);
            SX_CHECK(text.find("\"ps_blob\":\"\"") != std::string::npos);
        }

        // Offline warm-up over that book translates the vertex stage alone for
        // the depth-only record (one shader) and both stages for the two-stage
        // record (three shaders in all), fails nothing and marks no key bad.
        {
            blackwall::gpu::WarmupOptions options;
            options.book_directory = book_dir.string();
            options.workers = 1;
            options.wait_ms = 5000;
            const blackwall::gpu::WarmupSummary summary =
                blackwall::gpu::WarmPipelineBook(options);
            SX_CHECK_EQ(summary.report.entries, uint64_t{2});
            SX_CHECK_EQ(summary.report.unique, uint64_t{2});
            SX_CHECK_EQ(summary.report.warmed, uint64_t{2});
            SX_CHECK_EQ(summary.report.failed, uint64_t{0});
            SX_CHECK_EQ(summary.report.skipped_bad, uint64_t{0});
            SX_CHECK_EQ(summary.shaders_translated, uint64_t{3});
            blackwall::gpu::PipelineWorkerPool check_pool(
                1, 5000, blackwall::gpu::kDefaultSlowPipelineMicros,
                blackwall::gpu::kDefaultBadPipelineStrikes);
            SX_CHECK(check_pool.LoadJournal(
                (book_dir / std::string(blackwall::gpu::kPipelineJournalFileName)).string()));
            SX_CHECK(!check_pool.IsBad(depth_entry->key));
            SX_CHECK(!check_pool.IsBad(both_entry->key));
        }

        // In-run preload at device creation lifts the same book without a
        // refusal, so the depth-only record preloads its vertex stage alone.
        {
            SX_CHECK(_putenv_s("BLACKWALL_PIPELINE_WARMUP", "1") == 0);
            SX_CHECK(_putenv_s("BLACKWALL_PIPELINE_WAIT_MS", "5000") == 0);
            SX_CHECK(_putenv_s("BLACKWALL_PIPELINE_WORKERS", "2") == 0);
            D3D12XBOX_CREATE_DEVICE_PARAMETERS preload_params{};
            preload_params.Version = 1;
            preload_params.PreferWarp = 1;
            uint64_t preload_dev = 0;
            SX_CHECK_EQ(D3D12XboxCreateSyntheticDevice(&preload_params, &preload_dev), 0);
            SX_CHECK(preload_dev != 0);
            D3D12XBOX_PIPELINE_CACHE_STATS preload_stats{};
            bool preload_done = false;
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(15);
            while (std::chrono::steady_clock::now() < deadline) {
                SX_CHECK_EQ(D3D12XboxGetPipelineCacheStats(preload_dev, &preload_stats), 0);
                if ((preload_stats.PsoPreloadSubmitted > 0 &&
                     preload_stats.PsoPreloaded >= preload_stats.PsoPreloadSubmitted) ||
                    preload_stats.PsoPreloadDeferred > 0 ||
                    preload_stats.PsoPreloadCancelled > 0) {
                    preload_done = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            SX_CHECK(preload_done);
            SX_CHECK_EQ(preload_stats.PsoPreloadEntries, uint64_t{2});
            SX_CHECK_EQ(preload_stats.PsoPreloadAdmitted, uint64_t{2});
            SX_CHECK_EQ(preload_stats.PsoPreloadSubmitted, uint64_t{2});
            SX_CHECK_EQ(preload_stats.PsoPreloaded, uint64_t{2});
            SX_CHECK_EQ(preload_stats.PsoPreloadRefused, uint64_t{0});
            SX_CHECK_EQ(D3D12XboxDestroyDevice(preload_dev), 0);
            SX_CHECK(_putenv_s("BLACKWALL_PIPELINE_WARMUP", "0") == 0);
        }

        SX_CHECK_EQ(D3D12XboxDestroyRootSignature(dev, root), 0);
        vs_blob->Release();
        ps_blob->Release();
    }
#endif

    SX_CHECK_EQ(D3D12XboxDestroyDevice(dev), 0);

    // 4. XboxBvhBuilder.dll extended APIs (prebuild, build, update, stats, single-ray trace)
    D3D12XBOX_RT_AS_PREBUILD_INFO bvh_pre{};
    SX_CHECK_EQ(XboxBvhGetPrebuildInfo(2, D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE, &bvh_pre), 0);
    SX_CHECK(bvh_pre.ResultDataMaxSizeInBytes >= 256);
    SX_CHECK(bvh_pre.UpdateScratchDataSizeInBytes >= 256);

    SCARLETT_BVH_BUILD_DESC bdesc{};
    bdesc.Triangles = tris;
    bdesc.TriangleCount = 2;
    bdesc.BuildFlags = D3D12XBOX_AS_BUILD_FLAG_ALLOW_UPDATE;
    uint64_t blas = 0;
    SX_CHECK_EQ(XboxBvhBuildBlas(&bdesc, &blas), 0);

    SCARLETT_BVH_STATS bstats{};
    SX_CHECK_EQ(XboxBvhGetStats(blas, &bstats), 0);
    SX_CHECK_EQ(bstats.TriangleCount, 2u);
    SX_CHECK(bstats.NodeCount >= 1u);

    // Update BLAS geometry (move first triangle closer to z = 1.5)
    tris[0] = MakeTri(1.5f, 0.2f, 1.0f, 0.3f);
    SX_CHECK_EQ(XboxBvhUpdateBlas(blas, &bdesc), 0);

    uint64_t tlas = 0;
    SX_CHECK_EQ(XboxBvhBuildTlas(&blas, 1, &tlas), 0);

    SCARLETT_RAY_DESC ray{};
    ray.Origin[0] = 0.0f; ray.Origin[1] = 0.0f; ray.Origin[2] = 0.0f;
    ray.Direction[0] = 0.0f; ray.Direction[1] = 0.0f; ray.Direction[2] = 1.0f;
    ray.TMin = 0.001f;
    ray.TMax = 100.0f;
    SCARLETT_RAY_HIT hit{};
    SX_CHECK_EQ(XboxBvhTraceSingleRay(tlas, &ray, &hit), 0);
    SX_CHECK_EQ(hit.Hit, 1u);
    SX_CHECK(std::fabs(hit.T - 1.5f) < 0.01f);

    // Ray pointing away should miss
    ray.Direction[2] = -1.0f;
    SCARLETT_RAY_HIT miss{};
    SX_CHECK_EQ(XboxBvhTraceSingleRay(tlas, &ray, &miss), 0);
    SX_CHECK_EQ(miss.Hit, 0u);

    SX_CHECK_EQ(XboxBvhDestroy(tlas), 0);
    SX_CHECK_EQ(XboxBvhDestroy(blas), 0);

    // Tier 3, Track 3: the argument-clamping pass the command list's
    // ExecuteIndirect runs before it forwards.  A draw's counts are bounded
    // by the buffer they name and a dispatch's groups by the host's 65535.
    {
        uint32_t draw[4] = {0x00FFFFFFu, 0xFFFFFFFFu, 0u, 0u};
        const uint64_t sizes[1] = {4096u};
        SX_CHECK_EQ(D3D12XboxClampIndirectArguments(0u, 16u, 1u, draw, sizes, 1u), 0);
        SX_CHECK(draw[0] == 4096u / 4u);
        SX_CHECK(draw[1] == 0xFFFFFFFFu);

        uint32_t dispatch[3] = {0xFFFFFu, 0x12345u, 7u};
        SX_CHECK_EQ(D3D12XboxClampIndirectArguments(1u, 12u, 1u, dispatch, nullptr, 0u), 0);
        SX_CHECK(dispatch[0] == 65535u);
        SX_CHECK(dispatch[1] == 65535u);
        SX_CHECK(dispatch[2] == 7u);

        // Two records at a stride of 16, both clamped.
        uint32_t two[8] = {0x100000u, 1u, 0u, 0u, 8u, 0x7FFFFFFFu, 0u, 0u};
        SX_CHECK_EQ(D3D12XboxClampIndirectArguments(0u, 16u, 2u, two, sizes, 1u), 0);
        SX_CHECK(two[0] == 1024u);
        SX_CHECK(two[4] == 8u);

        SX_CHECK(D3D12XboxClampIndirectArguments(0u, 16u, 1u, nullptr, sizes, 1u) != 0);
    }

#if defined(_WIN32)
    if (RunConsoleSamplerCoverageStandIn() != 0) return 1;
    if (RunComVtableParity() != 0) return 1;

    // F43: the out-of-line command-list header, first as a contract and then on
    // the live proxies a title is handed.
    if (CheckOutOfLineHeaderContract() != 0) return 1;
    if (RunOutOfLineHeaderLive() != 0) return 1;
    if (RunResidencyPriorityWarpProbe() != 0) return 1;
    if (RunCopyShapeCompatibilityWarpProbe() != 0) return 1;
    if (RunResolveValidationWarpProbe() != 0) return 1;
    if (RunRootBindingPromotionWarpProbe() != 0) return 1;
    if (RunXDisplayCaptureWarpProbe() != 0) return 1;
    // Issue #1223: the COM cache-record counters reach the removal snapshot.
    if (RunComCacheRecordRemovalSnapshotProbe() != 0) return 1;
#endif

    std::cout << "[PASS] test_d3d12_xs_abi (adapter=" << rt_caps.AdapterName
              << ", hw_dxr_tier=" << rt_caps.HardwareRaytracingTier
              << ", active_rt_backend="
              << (rt_caps.ActiveBackend == D3D12XBOX_RT_BACKEND_HARDWARE_DXR ? "DXR" : "SoftwareBVH")
              << ")\n";
    return 0;
}
