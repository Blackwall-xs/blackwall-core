// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"
#include <iostream>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/vulkan_backend.h"

int main() {
    blackwall::VulkanBackend vk;
    const auto st = vk.Initialize();
    if (!st.ok()) {
        std::cout << "[SKIP] test_vulkan_backend (" << st.message << ")\n";
        return 0;
    }

    SX_REQUIRE(vk.IsInitialized());
    const auto info = vk.AdapterInfo();
    SX_REQUIRE(!info.description.empty());
    SX_REQUIRE(info.api_version_major >= 1);
    SX_REQUIRE(vk.VerifyCommandSubmission().ok());
    SX_REQUIRE(vk.VerifyBufferRoundTrip(4096u).ok());
    vk.Shutdown();
    SX_REQUIRE(!vk.IsInitialized());

    // Verify d3d12_xs -> VulkanBackend bridge (backend info + buffer copy)
    uint64_t dev = 0;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &dev) == 0);
    D3D12XBOX_BACKEND_INFO binfo{};
    SX_REQUIRE(D3D12XboxQueryBackendInfo(dev, &binfo) == 0);
    SX_REQUIRE(binfo.VulkanAvailable == 1u);
    SX_REQUIRE(binfo.VulkanApiVersion != 0u);
    SX_REQUIRE(D3D12XboxExecuteVulkanBufferCopy(dev, 4096u) == 0);
    SX_REQUIRE(D3D12XboxDestroyDevice(dev) == 0);

    std::cout << "[PASS] test_vulkan_backend (adapter=" << info.description
              << ", vk=" << info.api_version_major << "." << info.api_version_minor
              << "." << info.api_version_patch
              << ", rt_pipe=" << info.supports_ray_tracing_pipeline
              << ", ray_query=" << info.supports_ray_query
              << ", vkd3d_proton=" << info.vkd3d_proton_available << ")\n";
    return 0;
}
