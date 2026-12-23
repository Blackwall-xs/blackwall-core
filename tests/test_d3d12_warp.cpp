// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"
#include <filesystem>
#include <iostream>

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/shader_ir.h"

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
    // A second shutdown is a no-op.
    BlackwallShutdownD3D12Shim();
    // The device was released, so destroying its handle now reports it unknown.
    SX_REQUIRE(D3D12XboxDestroyDevice(shim_device) == -2);
#endif

    std::cout << "[test_d3d12_warp] PASSED (hash=0x" << std::hex << h1 << std::dec << ")\n";
    return 0;
}
