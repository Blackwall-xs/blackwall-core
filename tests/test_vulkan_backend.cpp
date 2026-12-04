#include "sx_check.h"
#include <iostream>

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

    std::cout << "[PASS] test_vulkan_backend (adapter=" << info.description
              << ", vk=" << info.api_version_major << "." << info.api_version_minor
              << "." << info.api_version_patch
              << ", rt_pipe=" << info.supports_ray_tracing_pipeline
              << ", ray_query=" << info.supports_ray_query
              << ", vkd3d_proton=" << info.vkd3d_proton_available << ")\n";
    return 0;
}
