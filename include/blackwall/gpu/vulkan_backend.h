#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "blackwall/core/status.h"

namespace blackwall {

struct VulkanAdapterInfo {
    std::string description;
    uint32_t api_version_major = 0;
    uint32_t api_version_minor = 0;
    uint32_t api_version_patch = 0;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t device_type = 0;  // VkPhysicalDeviceType
    bool supports_ray_tracing_pipeline = false;
    bool supports_acceleration_structure = false;
    bool supports_ray_query = false;
    bool supports_dynamic_rendering = false;
    bool vkd3d_proton_available = false;
};

// Cross-platform Vulkan GPU backend (dynamically loads vulkan-1.dll / libvulkan.so.1
// and probes vkd3d-proton availability without requiring a compile-time Vulkan SDK).
class VulkanBackend {
public:
    VulkanBackend();
    ~VulkanBackend();

    VulkanBackend(const VulkanBackend&) = delete;
    VulkanBackend& operator=(const VulkanBackend&) = delete;

    Status Initialize();
    void Shutdown();
    bool IsInitialized() const noexcept;

    const VulkanAdapterInfo& AdapterInfo() const noexcept { return adapter_info_; }

    // Allocates a command buffer, records an empty primary command buffer, submits
    // it to the graphics/compute queue with a VkFence, and waits for completion.
    Status VerifyCommandSubmission();

    // Creates two host-visible/device-local VkBuffers, allocates VkDeviceMemory,
    // writes a test pattern, records vkCmdCopyBuffer, submits + waits on VkFence,
    // and verifies the copied bytes match on real Vulkan hardware.
    Status VerifyBufferRoundTrip(uint32_t byte_size = 4096u);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    VulkanAdapterInfo adapter_info_{};
};

}  // namespace blackwall
