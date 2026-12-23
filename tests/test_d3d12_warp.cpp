// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/shader_ir.h"

#if defined(_WIN32)
#include <d3d12.h>
namespace {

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
constexpr int kGuestDevCreateCommandList = 12;
constexpr int kGuestDevCreateCommittedResource = 27;
constexpr int kGuestDevCreateFence = 36;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kListClose = 9;

// Issue #1063: the issue #999 switches route the small shadow staging copy
// through the GPU_UPLOAD sub-allocator route decision and the standing copy
// slab pool. With GPU_UPLOAD opted out the sub-allocator route must count a
// standalone fallback, and the standing pool must lease and return one
// pre-zeroed copy slab for the small flush.
void TestIssue1063AllocatorRouting() {
    _putenv_s("BLACKWALL_GPU_UPLOAD", "0");
    _putenv_s("BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS", "1");
    _putenv_s("BLACKWALL_STANDING_COPY_SLABS", "1");
    D3D12XBOX_SHADOW_SYNC_STATS before{};
    SX_REQUIRE(D3D12XboxGetShadowSyncStats(&before) == 0);

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t handle = 0;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &handle) == 0);
    SX_REQUIRE(handle != 0);
    void* guest_device = nullptr;
    SX_REQUIRE(D3D12XboxCreateGuestDevice(handle, &guest_device) == 0);
    SX_REQUIRE(guest_device != nullptr);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateCommandQueue, &queue_desc,
                         static_cast<void*>(nullptr), &queue) == 0);
    void* allocator = nullptr;
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateCommandAllocator,
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT},
                         static_cast<void*>(nullptr), &allocator) == 0);
    void* list = nullptr;
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateCommandList, uintptr_t{0},
                         uintptr_t{D3D12_COMMAND_LIST_TYPE_DIRECT}, allocator,
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr), &list) == 0);
    void* fence = nullptr;
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateFence, uintptr_t{0},
                         uintptr_t{D3D12_FENCE_FLAG_NONE}, static_cast<void*>(nullptr),
                         &fence) == 0);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 8192;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* resource = nullptr;
    SX_REQUIRE(CallGuest(guest_device, kGuestDevCreateCommittedResource, &heap,
                         uintptr_t{D3D12_HEAP_FLAG_NONE}, &desc,
                         uintptr_t{D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
                         static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                         &resource) == 0);
    SX_REQUIRE(resource != nullptr);
    const uint64_t va = static_cast<uint64_t>(CallGuest(
        resource, kGuestResGetGpuVa, uintptr_t{0}, uintptr_t{0}, uintptr_t{0}));
    SX_REQUIRE(va != 0);

    uint8_t* mapped = nullptr;
    SX_REQUIRE(CallGuest(resource, kGuestResMap, uintptr_t{0},
                         static_cast<void*>(nullptr), &mapped) == 0);
    SX_REQUIRE(mapped != nullptr);
    uint8_t payload[256];
    for (size_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = static_cast<uint8_t>(i + 1u);
    }
    std::memcpy(mapped + 4096, payload, sizeof(payload));
    D3D12_RANGE written{4096, 4096 + sizeof(payload)};
    SX_REQUIRE(CallGuest(resource, kGuestResUnmap, uintptr_t{0}, &written,
                         uintptr_t{0}) == 0);

    (void)allocator;
    SX_REQUIRE(CallGuest(list, kListClose) == 0);
    void* lists[] = {list};
    SX_REQUIRE(CallGuest(queue, kQueueExecuteCommandLists, uintptr_t{1},
                         static_cast<void*>(lists), uintptr_t{0}) == 0);
    SX_REQUIRE(CallGuest(queue, 16, fence, uintptr_t{1}, uintptr_t{0}) == 0);
    SX_REQUIRE(CallGuest(fence, 9, uintptr_t{1}, uintptr_t{0}, uintptr_t{0}) == 0);

    D3D12XBOX_SHADOW_SYNC_STATS after{};
    SX_REQUIRE(D3D12XboxGetShadowSyncStats(&after) == 0);
    SX_REQUIRE(after.GpuUploadSuballocFallbacks - before.GpuUploadSuballocFallbacks >= 1u);
    SX_REQUIRE(after.StandingCopySlabAcquires - before.StandingCopySlabAcquires >= 1u);
    SX_REQUIRE(after.StandingCopySlabReleases - before.StandingCopySlabReleases ==
               after.StandingCopySlabAcquires - before.StandingCopySlabAcquires);

    if (fence) CallGuest(fence, kGuestRelease);
    if (list) CallGuest(list, kGuestRelease);
    if (allocator) CallGuest(allocator, kGuestRelease);
    if (queue) CallGuest(queue, kGuestRelease);
    if (resource) CallGuest(resource, kGuestRelease);
    if (guest_device) CallGuest(guest_device, kGuestRelease);
    if (handle) D3D12XboxDestroyDevice(handle);
    _putenv_s("BLACKWALL_GPU_UPLOAD", "");
    _putenv_s("BLACKWALL_GPU_UPLOAD_SUBALLOC_SLABS", "");
    _putenv_s("BLACKWALL_STANDING_COPY_SLABS", "");
}

}  // namespace
#endif

int main() {
    blackwall::D3D12Backend backend;
    auto st = backend.Initialize(true, false);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(backend.IsInitialized());

    const auto& info = backend.AdapterInfo();
    std::cout << "[test_d3d12_warp] Adapter=\"" << info.description
              << "\" WARP=" << (info.is_warp ? "yes" : "no")
              << " Device5=" << (info.supports_device5 ? "yes" : "no")
              << " DXR_Tier=" << info.raytracing_tier << "\n";

    blackwall::FrameBufferRgba8 fb1;
    st = backend.RenderTestTriangle(256, 256, fb1);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(fb1.pixels.size() == 256u * 256u * 4u);

    // Center pixel must be inside the rendered triangle (not the dark blue clear color).
    const size_t center_idx = (128u * 256u + 128u) * 4u;
    const uint8_t cr = fb1.pixels[center_idx + 0];
    const uint8_t cg = fb1.pixels[center_idx + 1];
    const uint8_t cb = fb1.pixels[center_idx + 2];
    SX_REQUIRE(cr > 60 || cg > 60 || cb > 60);

    // Corner pixel (0,0) must match the dark clear color.
    SX_REQUIRE(fb1.pixels[0] < 30 && fb1.pixels[1] < 35 && fb1.pixels[2] < 50);

    // Second render must produce the exact same deterministic FNV-1a hash.
    blackwall::FrameBufferRgba8 fb2;
    st = backend.RenderTestTriangle(256, 256, fb2);
    SX_REQUIRE(st.ok());
    const uint64_t h1 = fb1.ComputeFnv1aHash();
    const uint64_t h2 = fb2.ComputeFnv1aHash();
    SX_REQUIRE(h1 == h2);

    const auto ppm_path = std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_d3d12_warp_tri.ppm";
    SX_REQUIRE(fb1.WritePpm(ppm_path.string()).ok());
    SX_REQUIRE(std::filesystem::exists(ppm_path));

    // Shader container inspection check (synthetic DXBC/DXIL header with RDAT chunk)
    std::vector<uint8_t> fake_dxil(64, 0);
    fake_dxil[0] = 'D'; fake_dxil[1] = 'X'; fake_dxil[2] = 'B'; fake_dxil[3] = 'C';
    fake_dxil[28] = 2;  // 2 chunks
    fake_dxil[32] = 40; // chunk 0 offset
    fake_dxil[36] = 48; // chunk 1 offset
    fake_dxil[40] = 'D'; fake_dxil[41] = 'X'; fake_dxil[42] = 'I'; fake_dxil[43] = 'L';
    fake_dxil[48] = 'R'; fake_dxil[49] = 'D'; fake_dxil[50] = 'A'; fake_dxil[51] = 'T';

    blackwall::ShaderModuleInfo sh_info;
    SX_REQUIRE(blackwall::InspectShaderContainer(fake_dxil, sh_info).ok());
    SX_REQUIRE(sh_info.kind == blackwall::ShaderContainerKind::Dxil);
    SX_REQUIRE(sh_info.has_raytracing_exports);

#if defined(_WIN32)
    // Issue #1070: an open shim device must be torn down by
    // BlackwallShutdownD3D12Shim while the host graphics stack is still
    // loaded, not from DLL_PROCESS_DETACH under the Windows loader lock.
    D3D12XBOX_CREATE_DEVICE_PARAMETERS shim_params{};
    shim_params.Version = 1;
    shim_params.PreferWarp = 1;
    uint64_t shim_device = 0;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&shim_params, &shim_device) == 0);
    SX_REQUIRE(shim_device != 0);
    D3D12XBOX_PRESENT_PLANE_PARAMETERS plane{};
    plane.Width = 64;
    plane.Height = 64;
    for (int frame = 0; frame < 2; ++frame) {
        uint64_t token = 0;
        SX_REQUIRE(D3D12XboxWaitFrameEventX(shim_device, &token) == 0);
        plane.Token = token;
        SX_REQUIRE(D3D12XboxPresentX(shim_device, &plane) == 0);
    }
    BlackwallShutdownD3D12Shim();
    // Issue #1063: the class B allocator wiring is driven through a live small
    // shadow flush with both #999 switches armed.
    TestIssue1063AllocatorRouting();
    // A second shutdown is a no-op.
    BlackwallShutdownD3D12Shim();
    // The device was released, so destroying its handle now reports it unknown.
    SX_REQUIRE(D3D12XboxDestroyDevice(shim_device) == -2);
#endif

    std::cout << "[test_d3d12_warp] PASSED (hash=0x" << std::hex << h1 << std::dec << ")\n";
    return 0;
}
