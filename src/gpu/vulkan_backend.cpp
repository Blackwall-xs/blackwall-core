// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/vulkan_backend.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "blackwall/gpu/vulkan_quirks.h"
#include "blackwall/gpu/vulkan_descriptor_heap.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace blackwall {

namespace gpu {

void PublishGpuBackendSwitch(const char* backend) {
    const std::string value = backend ? backend : "";
#if defined(_WIN32)
    _putenv_s(kGpuBackendEnvVar, value.c_str());
#else
    setenv(kGpuBackendEnvVar, value.c_str(), 1);
#endif
}

}  // namespace gpu

namespace {

// Minimal Vulkan 1.0 ABI definitions (zero external SDK header dependency).
using VkResult = int32_t;
using VkFlags = uint32_t;
using VkBool32 = uint32_t;

constexpr VkResult VK_SUCCESS = 0;
constexpr VkResult VK_TIMEOUT = 1;
constexpr uint32_t VK_STRUCTURE_TYPE_APPLICATION_INFO = 0;
constexpr uint32_t VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1;
constexpr uint32_t VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2;
constexpr uint32_t VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3;
constexpr uint32_t VK_STRUCTURE_TYPE_SUBMIT_INFO = 4;
constexpr uint32_t VK_STRUCTURE_TYPE_BIND_SPARSE_INFO = 7;
constexpr uint32_t VK_STRUCTURE_TYPE_FENCE_CREATE_INFO = 8;
constexpr uint32_t VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO = 1000207002u;
constexpr uint32_t VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO = 1000207005u;
constexpr uint32_t VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO = 1000207006u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES =
    1000207000u;
constexpr uint32_t VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 = 1000314000u;
constexpr uint32_t VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2 = 1000314001u;
constexpr uint32_t VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 = 1000314002u;
constexpr uint32_t VK_STRUCTURE_TYPE_DEPENDENCY_INFO = 1000314003u;
constexpr uint32_t VK_STRUCTURE_TYPE_SUBMIT_INFO_2 = 1000314004u;
constexpr uint32_t VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO = 1000314005u;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO = 1000314006u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES =
    1000314007u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 = 1000059000u;
constexpr uint32_t VK_SEMAPHORE_TYPE_BINARY = 0;
constexpr uint32_t VK_SEMAPHORE_TYPE_TIMELINE = 1;
[[maybe_unused]] constexpr uint32_t VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT = 0x00010000u;
constexpr uint32_t VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12;
constexpr uint32_t VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO = 1000044002u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES = 1000044003u;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x00000001u;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x00000002u;
constexpr uint32_t VK_BUFFER_CREATE_SPARSE_BINDING_BIT = 0x00000001u;
constexpr uint32_t VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT = 0x00000002u;
constexpr uint32_t VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002u;
constexpr uint32_t VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x00000004u;
constexpr uint32_t VK_QUEUE_GRAPHICS_BIT = 0x00000001u;
constexpr uint32_t VK_QUEUE_COMPUTE_BIT = 0x00000002u;
constexpr uint32_t VK_QUEUE_SPARSE_BINDING_BIT = 0x00000010u;
constexpr uint32_t VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT = 0x00000002u;
constexpr uint32_t VK_COMMAND_BUFFER_LEVEL_PRIMARY = 0;
constexpr uint32_t VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT = 0x00000001u;
constexpr uint32_t VK_MAX_PHYSICAL_DEVICE_NAME_SIZE = 256;
constexpr uint32_t VK_UUID_SIZE = 16;
constexpr uint32_t VK_MAX_EXTENSION_NAME_SIZE = 256;

struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;
struct VkCommandPool_T;
struct VkCommandBuffer_T;
struct VkFence_T;
struct VkBuffer_T;
struct VkDeviceMemory_T;

using VkInstance = VkInstance_T*;
using VkPhysicalDevice = VkPhysicalDevice_T*;
using VkDevice = VkDevice_T*;
using VkQueue = VkQueue_T*;
using VkCommandPool = VkCommandPool_T*;
using VkCommandBuffer = VkCommandBuffer_T*;
using VkFence = VkFence_T*;
using VkBuffer = VkBuffer_T*;
using VkDeviceMemory = VkDeviceMemory_T*;
using VkDeviceSize = uint64_t;
using VkDeviceAddress = uint64_t;

struct VkApplicationInfo {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct alignas(8) VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint8_t pipelineCacheUUID[VK_UUID_SIZE];
    uint8_t limits_and_sparse[1024];
};

struct VkQueueFamilyProperties {
    VkFlags queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    uint32_t minImageTransferGranularity[3];
};

struct VkExtensionProperties {
    char extensionName[VK_MAX_EXTENSION_NAME_SIZE];
    uint32_t specVersion;
};

struct VkDeviceQueueCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

struct VkPhysicalDeviceDynamicRenderingFeatures {
    uint32_t sType;
    void* pNext;
    VkBool32 dynamicRendering;
};

// Issue #1003: the feature structs of synchronization2 and timeline
// semaphores, chained into vkGetPhysicalDeviceFeatures2 and vkCreateDevice.
struct VkPhysicalDeviceFeatures {
    VkBool32 features[55];
};

struct VkPhysicalDeviceFeatures2 {
    uint32_t sType;
    void* pNext;
    VkPhysicalDeviceFeatures features;
};

struct VkPhysicalDeviceSynchronization2Features {
    uint32_t sType;
    void* pNext;
    VkBool32 synchronization2;
};

struct VkPhysicalDeviceTimelineSemaphoreFeatures {
    uint32_t sType;
    void* pNext;
    VkBool32 timelineSemaphore;
};

// Stage F60: the feature structs of the modern paths, chained at device
// creation. Zero external SDK header dependency, as the rest of the file.
struct VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT {
    uint32_t sType;
    void* pNext;
    VkBool32 graphicsPipelineLibrary;
};

struct VkPhysicalDeviceMeshShaderFeaturesEXT {
    uint32_t sType;
    void* pNext;
    VkBool32 taskShader;
    VkBool32 meshShader;
};

struct VkPhysicalDeviceDescriptorHeapFeaturesEXT {
    uint32_t sType;
    void* pNext;
    VkBool32 descriptorHeap;
    VkBool32 descriptorHeapCaptureReplay;
};

// Issue #1004: the descriptor-buffer and push-descriptor ABI, and the buffer
// device address feature and query that VK_EXT_descriptor_buffer depends on.
struct VkPhysicalDeviceBufferDeviceAddressFeatures {
    uint32_t sType;
    void* pNext;
    VkBool32 bufferDeviceAddress;
    VkBool32 bufferDeviceAddressCaptureReplay;
    VkBool32 bufferDeviceAddressMultiDevice;
};

struct VkPhysicalDeviceDescriptorBufferPropertiesEXT {
    uint32_t sType;
    void* pNext;
    VkBool32 combinedImageSamplerDescriptorSingleArray;
    VkBool32 bufferlessPushDescriptors;
    VkBool32 allowSamplerImageViewPostSubmitCreation;
    VkDeviceSize descriptorBufferOffsetAlignment;
    uint32_t maxDescriptorBufferBindings;
    uint32_t maxResourceDescriptorBufferBindings;
    uint32_t maxSamplerDescriptorBufferBindings;
    uint32_t maxEmbeddedImmutableSamplerBindings;
    uint32_t maxEmbeddedImmutableSamplers;
    size_t bufferCaptureReplayDescriptorDataSize;
    size_t imageCaptureReplayDescriptorDataSize;
    size_t imageViewCaptureReplayDescriptorDataSize;
    size_t samplerCaptureReplayDescriptorDataSize;
    size_t accelerationStructureCaptureReplayDescriptorDataSize;
    size_t samplerDescriptorSize;
    size_t combinedImageSamplerDescriptorSize;
    size_t sampledImageDescriptorSize;
    size_t storageImageDescriptorSize;
    size_t uniformTexelBufferDescriptorSize;
    size_t robustUniformTexelBufferDescriptorSize;
    size_t storageTexelBufferDescriptorSize;
    size_t robustStorageTexelBufferDescriptorSize;
    size_t uniformBufferDescriptorSize;
    size_t robustUniformBufferDescriptorSize;
    size_t storageBufferDescriptorSize;
    size_t robustStorageBufferDescriptorSize;
    size_t inputAttachmentDescriptorSize;
    size_t accelerationStructureDescriptorSize;
    VkDeviceSize maxSamplerDescriptorBufferRange;
    VkDeviceSize maxResourceDescriptorBufferRange;
    VkDeviceSize samplerDescriptorBufferAddressSpaceSize;
    VkDeviceSize resourceDescriptorBufferAddressSpaceSize;
    VkDeviceSize descriptorBufferAddressSpaceSize;
};

struct VkPhysicalDeviceDescriptorBufferFeaturesEXT {
    uint32_t sType;
    void* pNext;
    VkBool32 descriptorBuffer;
    VkBool32 descriptorBufferCaptureReplay;
    VkBool32 descriptorBufferImageLayoutIgnored;
    VkBool32 descriptorBufferPushDescriptors;
};

struct VkPhysicalDevicePushDescriptorPropertiesKHR {
    uint32_t sType;
    void* pNext;
    uint32_t maxPushDescriptors;
};

struct VkPhysicalDeviceProperties2 {
    uint32_t sType;
    void* pNext;
    VkPhysicalDeviceProperties properties;
};

struct VkBufferDeviceAddressInfo {
    uint32_t sType;
    const void* pNext;
    VkBuffer buffer;
};

struct VkDescriptorAddressInfoEXT {
    uint32_t sType;
    const void* pNext;
    VkDeviceAddress address;
    VkDeviceSize range;
    uint32_t format;
};

union VkDescriptorDataEXT {
    const void* pSampler;
    const void* pCombinedImageSampler;
    const void* pInputAttachmentImage;
    const void* pSampledImage;
    const void* pStorageImage;
    const void* pUniformTexelBuffer;
    const void* pStorageTexelBuffer;
    const void* pUniformBuffer;
    const void* pStorageBuffer;
    VkDeviceAddress accelerationStructure;
};

struct VkDescriptorGetInfoEXT {
    uint32_t sType;
    const void* pNext;
    uint32_t type;
    VkDescriptorDataEXT data;
};

struct VkDescriptorBufferBindingInfoEXT {
    uint32_t sType;
    const void* pNext;
    VkDeviceAddress address;
    VkFlags usage;
};

// VK_EXT_graphics_pipeline_library. The library subsets a pipeline provides.
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT =
    1000320000u;
constexpr uint32_t VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT = 1000320002u;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR = 1000290000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT = 1000328000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT = 1000135009u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT =
    1000316000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT =
    1000316002u;
constexpr uint32_t VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT = 1000316003u;
constexpr uint32_t VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT = 1000316004u;
constexpr uint32_t VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT = 1000316011u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR =
    1000080000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES =
    1000257000u;
constexpr uint32_t VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO = 1000244001u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 = 1000059001u;
constexpr uint32_t VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT = 0x00020000u;
constexpr uint32_t VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT = 0x00200000u;
constexpr uint32_t VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT = 0x00400000u;
constexpr uint32_t VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR = 0x00000001u;
constexpr uint32_t VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT = 0x00000010u;
constexpr uint32_t kGraphicsPipelineLibraryVertexInputInterfaceBit = 0x00000001u;
constexpr uint32_t kGraphicsPipelineLibraryPreRasterizationShadersBit = 0x00000002u;
constexpr uint32_t kGraphicsPipelineLibraryFragmentShaderBit = 0x00000004u;
constexpr uint32_t kGraphicsPipelineLibraryFragmentOutputInterfaceBit = 0x00000008u;
// VK_PIPELINE_CREATE_LIBRARY_BIT_KHR and VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT.
constexpr uint32_t kPipelineCreateLibraryBit = 0x00000800u;
constexpr uint32_t kPipelineCreateLinkTimeOptimizationBit = 0x00000400u;

struct VkGraphicsPipelineLibraryCreateInfoEXT {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
};

struct VkPipelineLibraryCreateInfoKHR {
    uint32_t sType;
    const void* pNext;
    uint32_t libraryCount;
    void* const* pLibraries;
};

// Stage F60: the dma-buf import (VK_EXT_external_memory_dma_buf), the
// consumer of the /dev/udmabuf guest regions.
constexpr uint32_t VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR = 1000074000u;
constexpr uint32_t VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR = 1000074001u;
constexpr uint32_t VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT = 0x00000200u;

struct VkImportMemoryFdInfoKHR {
    uint32_t sType;
    const void* pNext;
    uint32_t handleType;
    int fd;
};

struct VkMemoryFdPropertiesKHR {
    uint32_t sType;
    void* pNext;
    uint32_t memoryTypeBits;
};

struct VkPipelineRenderingCreateInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t viewMask;
    uint32_t colorAttachmentCount;
    const uint32_t* pColorAttachmentFormats;
    uint32_t depthAttachmentFormat;
    uint32_t stencilAttachmentFormat;
};

struct VkCommandPoolCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
};

struct VkCommandBufferAllocateInfo {
    uint32_t sType;
    const void* pNext;
    VkCommandPool commandPool;
    uint32_t level;
    uint32_t commandBufferCount;
};

struct VkCommandBufferBeginInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const void* pInheritanceInfo;
};

struct VkSubmitInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const void* pWaitSemaphores;
    const VkFlags* pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer* pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const void* pSignalSemaphores;
};

struct VkFenceCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
};

struct VkBufferCreateInfo {
    uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkDeviceSize size;
    VkFlags usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
};

struct VkMemoryRequirements {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t memoryTypeBits;
};

struct VkMemoryType {
    VkFlags propertyFlags;
    uint32_t heapIndex;
};

struct VkMemoryHeap {
    VkDeviceSize size;
    VkFlags flags;
};

struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};

struct VkMemoryAllocateInfo {
    uint32_t sType;
    const void* pNext;
    VkDeviceSize allocationSize;
    uint32_t memoryTypeIndex;
};

struct VkSparseMemoryBind {
    VkDeviceSize resourceOffset;
    VkDeviceSize size;
    VkDeviceMemory memory;
    VkDeviceSize memoryOffset;
    VkFlags flags;
};

struct VkSparseBufferMemoryBindInfo {
    VkBuffer buffer;
    uint32_t bindCount;
    const VkSparseMemoryBind* pBinds;
};

struct VkBindSparseInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const void* pWaitSemaphores;
    uint32_t bufferBindCount;
    const VkSparseBufferMemoryBindInfo* pBufferBinds;
    uint32_t imageOpaqueBindCount;
    const void* pImageOpaqueBinds;
    uint32_t imageBindCount;
    const void* pImageBinds;
    uint32_t signalSemaphoreCount;
    const void* pSignalSemaphores;
};

struct VkBufferCopy {
    VkDeviceSize srcOffset;
    VkDeviceSize dstOffset;
    VkDeviceSize size;
};

#if defined(_WIN32)
#define VKAPI_PTR __stdcall
#else
#define VKAPI_PTR
#endif

using PFN_vkCmdDrawMeshTasksEXT = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
using PFN_vkVoidFunction = void(VKAPI_PTR*)(void);
using PFN_vkGetMemoryFdPropertiesKHR = VkResult(VKAPI_PTR*)(VkDevice, uint32_t, int,
                                                            VkMemoryFdPropertiesKHR*);
using PFN_vkGetPhysicalDeviceProperties2 = void(VKAPI_PTR*)(VkPhysicalDevice,
                                                            VkPhysicalDeviceProperties2*);
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);
using PFN_vkEnumerateInstanceVersion = VkResult(VKAPI_PTR*)(uint32_t*);
using PFN_vkCreateInstance = VkResult(VKAPI_PTR*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void(VKAPI_PTR*)(VkInstance, const void*);
using PFN_vkEnumeratePhysicalDevices = VkResult(VKAPI_PTR*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
using PFN_vkGetPhysicalDeviceFeatures = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceFeatures*);
using PFN_vkGetPhysicalDeviceQueueFamilyProperties = void(VKAPI_PTR*)(VkPhysicalDevice, uint32_t*, VkQueueFamilyProperties*);
using PFN_vkEnumerateDeviceExtensionProperties = VkResult(VKAPI_PTR*)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);
using PFN_vkCreateDevice = VkResult(VKAPI_PTR*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
using PFN_vkDestroyDevice = void(VKAPI_PTR*)(VkDevice, const void*);
using PFN_vkGetDeviceQueue = void(VKAPI_PTR*)(VkDevice, uint32_t, uint32_t, VkQueue*);
using PFN_vkCreateCommandPool = VkResult(VKAPI_PTR*)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*);
using PFN_vkDestroyCommandPool = void(VKAPI_PTR*)(VkDevice, VkCommandPool, const void*);
using PFN_vkAllocateCommandBuffers = VkResult(VKAPI_PTR*)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
using PFN_vkFreeCommandBuffers = void(VKAPI_PTR*)(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*);
using PFN_vkBeginCommandBuffer = VkResult(VKAPI_PTR*)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
using PFN_vkEndCommandBuffer = VkResult(VKAPI_PTR*)(VkCommandBuffer);
using PFN_vkCreateFence = VkResult(VKAPI_PTR*)(VkDevice, const VkFenceCreateInfo*, const void*, VkFence*);
using PFN_vkDestroyFence = void(VKAPI_PTR*)(VkDevice, VkFence, const void*);
using PFN_vkWaitForFences = VkResult(VKAPI_PTR*)(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t);
using PFN_vkQueueSubmit = VkResult(VKAPI_PTR*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
using PFN_vkQueueBindSparse = VkResult(VKAPI_PTR*)(VkQueue, uint32_t, const VkBindSparseInfo*, VkFence);
using PFN_vkGetPhysicalDeviceMemoryProperties = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
using PFN_vkCreateBuffer = VkResult(VKAPI_PTR*)(VkDevice, const VkBufferCreateInfo*, const void*, VkBuffer*);
using PFN_vkDestroyBuffer = void(VKAPI_PTR*)(VkDevice, VkBuffer, const void*);
using PFN_vkGetBufferMemoryRequirements = void(VKAPI_PTR*)(VkDevice, VkBuffer, VkMemoryRequirements*);
using PFN_vkAllocateMemory = VkResult(VKAPI_PTR*)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
using PFN_vkFreeMemory = void(VKAPI_PTR*)(VkDevice, VkDeviceMemory, const void*);
using PFN_vkBindBufferMemory = VkResult(VKAPI_PTR*)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
using PFN_vkMapMemory = VkResult(VKAPI_PTR*)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void**);
using PFN_vkUnmapMemory = void(VKAPI_PTR*)(VkDevice, VkDeviceMemory);
using PFN_vkCmdCopyBuffer = void(VKAPI_PTR*)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*);

// --- The Vulkan ABI the resources, the descriptors, the pipelines and the
// swap chain need. ---

constexpr uint32_t VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO = 19;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO = 20;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO = 22;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO = 24;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO = 25;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO = 26;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO = 27;
constexpr uint32_t VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO = 28;
constexpr uint32_t VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO = 29;
constexpr uint32_t VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30;
constexpr uint32_t VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO = 31;
constexpr uint32_t VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32;
constexpr uint32_t VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 33;
constexpr uint32_t VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 34;
constexpr uint32_t VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 35;
constexpr uint32_t VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14;
constexpr uint32_t VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15;
constexpr uint32_t VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO = 9;
constexpr uint32_t VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER = 44;
constexpr uint32_t VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER = 45;
[[maybe_unused]] constexpr uint32_t VK_STRUCTURE_TYPE_MEMORY_BARRIER = 46;
constexpr uint32_t VK_STRUCTURE_TYPE_SURFACE_KHR_CREATE_INFO = 1000009000u;
constexpr uint32_t VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR = 1000004000u;
constexpr uint32_t VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR = 1000006000u;
constexpr uint32_t VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR = 1000001000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PRESENT_INFO_KHR = 1000001001u;
constexpr uint32_t VK_STRUCTURE_TYPE_RENDERING_INFO = 1000044000u;
constexpr uint32_t VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO = 1000044001u;
// Issue #1006: HDR10 metadata and present wait/timing structure types.
constexpr uint32_t VK_STRUCTURE_TYPE_HDR_METADATA_EXT = 1000105000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR = 1000119000u;
constexpr uint32_t VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR = 1000119001u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT = 1000208000u;
constexpr uint32_t VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT = 1000208001u;
constexpr uint32_t VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT = 1000208002u;
constexpr uint32_t VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT = 1000208003u;
constexpr uint32_t VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT = 1000208004u;
constexpr uint32_t VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT = 1000208005u;
constexpr uint32_t VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT = 1000208006u;
constexpr uint32_t VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT = 1000208007u;
constexpr uint32_t VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT = 1000208008u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR = 1000248000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PRESENT_ID_KHR = 1000294000u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR = 1000294001u;
constexpr uint32_t VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR = 1000479001u;
constexpr uint32_t VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR = 1000479002u;
constexpr uint32_t VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR = 0x00000040u;
constexpr uint32_t VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT = 0x00000200u;
constexpr uint32_t VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT = 0x00000001u;
constexpr uint32_t VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT = 0x00000002u;
constexpr uint32_t VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT = 0x00000004u;
constexpr uint32_t VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT = 0x00000008u;
constexpr uint32_t VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT = 0x00000001u;
constexpr int32_t VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT = 1000208000;

constexpr uint32_t VK_LOAD_OP_LOAD = 0;
constexpr uint32_t VK_LOAD_OP_CLEAR = 1;
constexpr uint32_t VK_STORE_OP_STORE = 0;
constexpr uint32_t VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR = 0x00000002u;
constexpr uint32_t VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR = 0x00000004u;
constexpr uint32_t VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR = 0x00000008u;
constexpr uint32_t VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x00000010u;
constexpr uint32_t VK_SURFACE_EXTENT_SENTINEL = 0xFFFFFFFFu;
constexpr uint32_t VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT = 0x00000400u;

constexpr uint32_t VK_IMAGE_ASPECT_COLOR_BIT = 0x00000001u;
constexpr uint32_t VK_IMAGE_ASPECT_DEPTH_BIT = 0x00000002u;
constexpr uint32_t VK_IMAGE_ASPECT_STENCIL_BIT = 0x00000004u;
constexpr uint32_t VK_IMAGE_VIEW_TYPE_2D = 1;
constexpr uint32_t VK_IMAGE_VIEW_TYPE_CUBE = 3;
[[maybe_unused]] constexpr uint32_t VK_FILTER_NEAREST = 0;
[[maybe_unused]] constexpr uint32_t VK_FILTER_LINEAR = 1;
constexpr uint32_t VK_SAMPLER_MIPMAP_MODE_NEAREST = 0;
[[maybe_unused]] constexpr uint32_t VK_SAMPLER_ADDRESS_MODE_REPEAT = 0;
[[maybe_unused]] constexpr uint32_t VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE = 2;
[[maybe_unused]] constexpr uint32_t VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT = 1;
constexpr uint32_t VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK = 0;
constexpr uint32_t VK_VERTEX_INPUT_RATE_VERTEX = 0;
constexpr uint32_t VK_POLYGON_MODE_FILL = 0;
[[maybe_unused]] constexpr uint32_t VK_CULL_MODE_NONE = 0;
[[maybe_unused]] constexpr uint32_t VK_CULL_MODE_FRONT_BIT = 0x1u;
[[maybe_unused]] constexpr uint32_t VK_CULL_MODE_BACK_BIT = 0x2u;
[[maybe_unused]] constexpr uint32_t VK_FRONT_FACE_COUNTER_CLOCKWISE = 0;
[[maybe_unused]] constexpr uint32_t VK_FRONT_FACE_CLOCKWISE = 1;
constexpr uint32_t VK_COLOR_COMPONENT_R_BIT = 0x1u;
constexpr uint32_t VK_COLOR_COMPONENT_G_BIT = 0x2u;
constexpr uint32_t VK_COLOR_COMPONENT_B_BIT = 0x4u;
constexpr uint32_t VK_COLOR_COMPONENT_A_BIT = 0x8u;
constexpr uint32_t VK_INDEX_TYPE_UINT16 = 0;
constexpr uint32_t VK_INDEX_TYPE_UINT32 = 1;
constexpr uint32_t VK_SHARING_MODE_EXCLUSIVE = 0;
constexpr uint32_t VK_SHARING_MODE_CONCURRENT = 1;
[[maybe_unused]] constexpr uint32_t VK_COLOR_SPACE_SRGB_NONLINEAR_KHR = 0;
constexpr uint32_t VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR = 0x00000001u;
constexpr uint32_t VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR = 0x00000001u;
constexpr uint32_t VK_PRESENT_MODE_FIFO_KHR = 0;
constexpr uint32_t VK_QUEUE_FAMILY_IGNORED = 0xFFFFFFFFu;
constexpr uint32_t VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x00000001u;
constexpr uint64_t VK_WHOLE_SIZE = 0xFFFFFFFFFFFFFFFFull;

// Whether a VkFormat is one of the depth-stencil formats the console uses.
constexpr bool IsDepthFormat(uint32_t format) {
    switch (format) {
        case gpu::vk::kFormatD16Unorm:
        case gpu::vk::kFormatD32Float:
        case gpu::vk::kFormatD24UnormS8Uint:
        case gpu::vk::kFormatD32S8Float:
            return true;
        default:
            return false;
    }
}

// The image aspect mask of a texture, from its format. A depth format without
// a stencil component (D16_UNORM, D32_SFLOAT) must only be given the depth
// aspect: naming a stencil aspect the format does not have makes the view and
// the barriers that use it invalid, and a render pass that names such a depth
// attachment on a stencil-less format is rejected, so nothing it draws lands.
constexpr uint32_t AspectMaskForFormat(uint32_t format, bool depth_stencil) {
    if (!depth_stencil) {
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
    switch (format) {
        case gpu::vk::kFormatD24UnormS8Uint:
        case gpu::vk::kFormatD32S8Float:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            // D16_UNORM, D32_SFLOAT and every other depth format the console
            // uses pack depth alone.
            return VK_IMAGE_ASPECT_DEPTH_BIT;
    }
}

struct VkImage_T;
struct VkImageView_T;
struct VkSampler_T;
struct VkShaderModule_T;
struct VkPipeline_T;
struct VkPipelineLayout_T;
struct VkPipelineCache_T;
struct VkRenderPass_T;
struct VkDescriptorSetLayout_T;
struct VkDescriptorPool_T;
struct VkDescriptorSet_T;
struct VkSemaphore_T;
struct VkSurfaceKHR_T;
struct VkSwapchainKHR_T;

using VkImage = VkImage_T*;
using VkImageView = VkImageView_T*;
using VkSampler = VkSampler_T*;
using VkShaderModule = VkShaderModule_T*;
using VkPipeline = VkPipeline_T*;
using VkPipelineLayout = VkPipelineLayout_T*;
using VkPipelineCache = VkPipelineCache_T*;
using VkRenderPass = VkRenderPass_T*;
using VkDescriptorSetLayout = VkDescriptorSetLayout_T*;
using VkDescriptorPool = VkDescriptorPool_T*;
using VkDescriptorSet = VkDescriptorSet_T*;
using VkSemaphore = VkSemaphore_T*;
using VkSurfaceKHR = VkSurfaceKHR_T*;
using VkSwapchainKHR = VkSwapchainKHR_T*;
using VkPresentModeKHR = uint32_t;

struct VkSurfaceFormatKHR {
    uint32_t format = 0;
    uint32_t colorSpace = 0;
};

struct VkImageSubresourceRange {
    uint32_t aspectMask = 0;
    uint32_t baseMipLevel = 0;
    uint32_t levelCount = 0;
    uint32_t baseArrayLayer = 0;
    uint32_t layerCount = 0;
};

struct VkImageCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t imageType = 0;
    uint32_t format = 0;
    uint32_t extent[3] = {0, 0, 0};
    uint32_t mipLevels = 1;
    uint32_t arrayLayers = 1;
    VkFlags samples = 1;
    VkFlags tiling = 0;
    VkFlags usage = 0;
    uint32_t sharingMode = 0;
    uint32_t queueFamilyIndexCount = 0;
    const uint32_t* pQueueFamilyIndices = nullptr;
    uint32_t initialLayout = 0;
};

// The component swizzle of a view. Identity (all VK_COMPONENT_SWIZZLE_IDENTITY,
// zero) is what every view here uses, but the member has to be present: it is
// 16 bytes the ICD steps over before it reads the subresource range, so leaving
// it out makes the view's aspect mask and mip levels come from the wrong place.
struct VkComponentMapping {
    uint32_t r = 0;
    uint32_t g = 0;
    uint32_t b = 0;
    uint32_t a = 0;
};

struct VkImageViewCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    VkImage image = nullptr;
    uint32_t viewType = 0;
    uint32_t format = 0;
    VkComponentMapping components{};
    VkImageSubresourceRange subresourceRange{};
};

struct VkSamplerCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t magFilter = 0;
    uint32_t minFilter = 0;
    uint32_t mipmapMode = 0;
    uint32_t addressModeU = 0;
    uint32_t addressModeV = 0;
    uint32_t addressModeW = 0;
    float mipLodBias = 0.0f;
    VkBool32 anisotropyEnable = 0;
    float maxAnisotropy = 1.0f;
    VkBool32 compareEnable = 0;
    uint32_t compareOp = 0;
    float minLod = 0.0f;
    float maxLod = 0.0f;
    uint32_t borderColor = 0;
    VkBool32 unnormalizedCoordinates = 0;
};

struct VkShaderModuleCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    size_t codeSize = 0;
    const uint32_t* pCode = nullptr;
};

struct VkPipelineShaderStageCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t stage = 0;
    VkShaderModule module = nullptr;
    const char* pName = nullptr;
    const void* pSpecializationInfo = nullptr;
};

struct VkDescriptorSetLayoutBinding {
    uint32_t binding = 0;
    uint32_t descriptorType = 0;
    uint32_t descriptorCount = 0;
    uint32_t stageFlags = 0;
    const void* pImmutableSamplers = nullptr;
};

struct VkDescriptorSetLayoutCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t bindingCount = 0;
    const VkDescriptorSetLayoutBinding* pBindings = nullptr;
};

struct VkDescriptorPoolSize {
    uint32_t type = 0;
    uint32_t descriptorCount = 0;
};

struct VkDescriptorPoolCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t maxSets = 0;
    uint32_t poolSizeCount = 0;
    const VkDescriptorPoolSize* pPoolSizes = nullptr;
};

struct VkDescriptorSetAllocateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkDescriptorPool descriptorPool = nullptr;
    uint32_t descriptorSetCount = 0;
    const VkDescriptorSetLayout* pSetLayouts = nullptr;
};

struct VkDescriptorBufferInfo {
    VkBuffer buffer = nullptr;
    VkDeviceSize offset = 0;
    VkDeviceSize range = 0;
};

struct VkDescriptorImageInfo {
    VkSampler sampler = nullptr;
    VkImageView imageView = nullptr;
    uint32_t imageLayout = 0;
};

struct VkWriteDescriptorSet {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkDescriptorSet dstSet = nullptr;
    uint32_t dstBinding = 0;
    uint32_t dstArrayElement = 0;
    uint32_t descriptorCount = 0;
    uint32_t descriptorType = 0;
    const VkDescriptorImageInfo* pImageInfo = nullptr;
    const VkDescriptorBufferInfo* pBufferInfo = nullptr;
    const void* pTexelBufferView = nullptr;
};

using PFN_vkGetBufferDeviceAddress = VkDeviceAddress(VKAPI_PTR*)(VkDevice,
                                                                  const VkBufferDeviceAddressInfo*);
using PFN_vkGetDescriptorSetLayoutSizeEXT = void(VKAPI_PTR*)(VkDevice, VkDescriptorSetLayout,
                                                             VkDeviceSize*);
using PFN_vkGetDescriptorSetLayoutBindingOffsetEXT = void(VKAPI_PTR*)(VkDevice,
                                                                      VkDescriptorSetLayout, uint32_t,
                                                                      VkDeviceSize*);
using PFN_vkGetDescriptorEXT = void(VKAPI_PTR*)(VkDevice, const VkDescriptorGetInfoEXT*,
                                                size_t, void*);
using PFN_vkCmdBindDescriptorBuffersEXT = void(VKAPI_PTR*)(
    VkCommandBuffer, uint32_t, const VkDescriptorBufferBindingInfoEXT*);
using PFN_vkCmdSetDescriptorBufferOffsetsEXT = void(VKAPI_PTR*)(
    VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const uint32_t*,
    const VkDeviceSize*);
using PFN_vkCmdPushDescriptorSetKHR = void(VKAPI_PTR*)(
    VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t,
    const VkWriteDescriptorSet*);

// VkPushConstantRange: a window of push constants and the stages that see it.
struct VkPushConstantRange {
    uint32_t stageFlags = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
};

struct VkPipelineLayoutCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t setLayoutCount = 0;
    const VkDescriptorSetLayout* pSetLayouts = nullptr;
    uint32_t pushConstantRangeCount = 0;
    const VkPushConstantRange* pPushConstantRanges = nullptr;
};

struct VkVertexInputBindingDescription {
    uint32_t binding = 0;
    uint32_t stride = 0;
    uint32_t inputRate = 0;
};

struct VkVertexInputAttributeDescription {
    uint32_t location = 0;
    uint32_t binding = 0;
    uint32_t format = 0;
    uint32_t offset = 0;
};

struct VkPipelineVertexInputStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t vertexBindingDescriptionCount = 0;
    const VkVertexInputBindingDescription* pVertexBindingDescriptions = nullptr;
    uint32_t vertexAttributeDescriptionCount = 0;
    const VkVertexInputAttributeDescription* pVertexAttributeDescriptions = nullptr;
};

struct VkPipelineInputAssemblyStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t topology = 0;
    VkBool32 primitiveRestartEnable = 0;
};

struct VkViewport {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    float minDepth = 0.0f;
    float maxDepth = 1.0f;
};

struct VkRect2D {
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct VkPipelineViewportStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t viewportCount = 0;
    const VkViewport* pViewports = nullptr;
    uint32_t scissorCount = 0;
    const VkRect2D* pScissors = nullptr;
};

struct VkPipelineRasterizationStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    VkBool32 depthClampEnable = 0;
    VkBool32 rasterizerDiscardEnable = 0;
    uint32_t polygonMode = 0;
    uint32_t cullMode = 0;
    uint32_t frontFace = 0;
    VkBool32 depthBiasEnable = 0;
    float depthBiasConstantFactor = 0.0f;
    float depthBiasClamp = 0.0f;
    float depthBiasSlopeFactor = 0.0f;
    float lineWidth = 1.0f;
};

struct VkPipelineMultisampleStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t rasterizationSamples = 1;
    VkBool32 sampleShadingEnable = 0;
    float minSampleShading = 0.0f;
    const void* pSampleMask = nullptr;
    VkBool32 alphaToCoverageEnable = 0;
    VkBool32 alphaToOneEnable = 0;
};

struct VkStencilOpState {
    uint32_t failOp = 0;
    uint32_t passOp = 0;
    uint32_t depthFailOp = 0;
    uint32_t compareOp = 0;
    uint32_t compareMask = 0;
    uint32_t writeMask = 0;
    uint32_t reference = 0;
};

struct VkPipelineDepthStencilStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    VkBool32 depthTestEnable = 0;
    VkBool32 depthWriteEnable = 0;
    uint32_t depthCompareOp = 0;
    VkBool32 depthBoundsTestEnable = 0;
    VkBool32 stencilTestEnable = 0;
    VkStencilOpState front{};
    VkStencilOpState back{};
    float depthBoundsMin = 0.0f;
    float depthBoundsMax = 0.0f;
};

struct VkPipelineColorBlendAttachmentState {
    VkBool32 blendEnable = 0;
    uint32_t srcColorBlendFactor = 0;
    uint32_t dstColorBlendFactor = 0;
    uint32_t colorBlendOp = 0;
    uint32_t srcAlphaBlendFactor = 0;
    uint32_t dstAlphaBlendFactor = 0;
    uint32_t alphaBlendOp = 0;
    uint32_t colorWriteMask = 0;
};

struct VkPipelineColorBlendStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    VkBool32 logicOpEnable = 0;
    uint32_t logicOp = 0;
    uint32_t attachmentCount = 0;
    const VkPipelineColorBlendAttachmentState* pAttachments = nullptr;
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

struct VkPipelineDynamicStateCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t dynamicStateCount = 0;
    const uint32_t* pDynamicStates = nullptr;
};

struct VkGraphicsPipelineCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t stageCount = 0;
    const VkPipelineShaderStageCreateInfo* pStages = nullptr;
    const VkPipelineVertexInputStateCreateInfo* pVertexInputState = nullptr;
    const VkPipelineInputAssemblyStateCreateInfo* pInputAssemblyState = nullptr;
    // The specification has pTessellationState between the input assembly and
    // the viewport of every graphics pipeline since Vulkan 1.0, whether or not
    // the pipeline has a tessellation stage. Leaving it out moves every member
    // from pViewportState on down by 8 bytes, so the ICD reads `layout` (a live
    // VkPipelineLayout) as `pDynamicState` and dereferences it. It has to be
    // here, at offset 48 on a 64-bit build, even when it stays null.
    const void* pTessellationState = nullptr;
    const VkPipelineViewportStateCreateInfo* pViewportState = nullptr;
    const VkPipelineRasterizationStateCreateInfo* pRasterizationState = nullptr;
    const VkPipelineMultisampleStateCreateInfo* pMultisampleState = nullptr;
    const VkPipelineDepthStencilStateCreateInfo* pDepthStencilState = nullptr;
    const VkPipelineColorBlendStateCreateInfo* pColorBlendState = nullptr;
    const VkPipelineDynamicStateCreateInfo* pDynamicState = nullptr;
    VkPipelineLayout layout = nullptr;
    VkRenderPass renderPass = nullptr;
    uint32_t subpass = 0;
    // Unused without VK_PIPELINE_CREATE_DERIVATIVE_BIT, and read by the
    // driver all the same.
    VkPipeline basePipelineHandle = nullptr;
    int32_t basePipelineIndex = 0;
};

struct VkComputePipelineCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    VkPipelineShaderStageCreateInfo stage{};
    VkPipelineLayout layout = nullptr;
    // Unused without VK_PIPELINE_CREATE_DERIVATIVE_BIT, and read by the driver
    // all the same: leaving them out makes the call read past the object.
    VkPipeline basePipelineHandle = nullptr;
    int32_t basePipelineIndex = 0;
};

struct VkMemoryBarrier {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags srcAccessMask = 0;
    VkFlags dstAccessMask = 0;
};

struct VkBufferMemoryBarrier {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t srcAccessMask = 0;
    uint32_t dstAccessMask = 0;
    uint32_t srcQueueFamilyIndex = 0;
    uint32_t dstQueueFamilyIndex = 0;
    VkBuffer buffer = nullptr;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
};

struct VkImageMemoryBarrier {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t srcAccessMask = 0;
    uint32_t dstAccessMask = 0;
    uint32_t oldLayout = 0;
    uint32_t newLayout = 0;
    uint32_t srcQueueFamilyIndex = 0;
    uint32_t dstQueueFamilyIndex = 0;
    VkImage image = nullptr;
    VkImageSubresourceRange subresourceRange{};
};

struct VkSemaphoreCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
};

struct VkSemaphoreTypeCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t semaphoreType = 0;
    uint64_t initialValue = 0;
};

struct VkSemaphoreSignalInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkSemaphore semaphore = nullptr;
    uint64_t value = 0;
};

struct VkSemaphoreWaitInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t semaphoreCount = 0;
    const VkSemaphore* pSemaphores = nullptr;
    const uint64_t* pValues = nullptr;
};

struct VkMemoryBarrier2 {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint64_t srcStageMask = 0;
    uint64_t srcAccessMask = 0;
    uint64_t dstStageMask = 0;
    uint64_t dstAccessMask = 0;
};

struct VkBufferMemoryBarrier2 {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint64_t srcStageMask = 0;
    uint64_t srcAccessMask = 0;
    uint64_t dstStageMask = 0;
    uint64_t dstAccessMask = 0;
    uint32_t srcQueueFamilyIndex = 0;
    uint32_t dstQueueFamilyIndex = 0;
    VkBuffer buffer = nullptr;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
};

struct VkImageMemoryBarrier2 {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint64_t srcStageMask = 0;
    uint64_t srcAccessMask = 0;
    uint64_t dstStageMask = 0;
    uint64_t dstAccessMask = 0;
    uint32_t oldLayout = 0;
    uint32_t newLayout = 0;
    uint32_t srcQueueFamilyIndex = 0;
    uint32_t dstQueueFamilyIndex = 0;
    VkImage image = nullptr;
    VkImageSubresourceRange subresourceRange{};
};

struct VkDependencyInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags dependencyFlags = 0;
    uint32_t memoryBarrierCount = 0;
    const VkMemoryBarrier2* pMemoryBarriers = nullptr;
    uint32_t bufferMemoryBarrierCount = 0;
    const VkBufferMemoryBarrier2* pBufferMemoryBarriers = nullptr;
    uint32_t imageMemoryBarrierCount = 0;
    const VkImageMemoryBarrier2* pImageMemoryBarriers = nullptr;
};

struct VkSemaphoreSubmitInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkSemaphore semaphore = nullptr;
    uint64_t value = 0;
    uint64_t stageMask = 0;
    uint32_t deviceIndex = 0;
};

struct VkCommandBufferSubmitInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkCommandBuffer commandBuffer = nullptr;
    uint32_t deviceMask = 0;
};

struct VkSubmitInfo2 {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    uint32_t waitSemaphoreInfoCount = 0;
    const VkSemaphoreSubmitInfo* pWaitSemaphoreInfos = nullptr;
    uint32_t commandBufferInfoCount = 0;
    const VkCommandBufferSubmitInfo* pCommandBufferInfos = nullptr;
    uint32_t signalSemaphoreInfoCount = 0;
    const VkSemaphoreSubmitInfo* pSignalSemaphoreInfos = nullptr;
};

struct VkSurfaceKHRCreateInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    void* hinstance = nullptr;
    void* hwnd = nullptr;
};

// Minimal X11 surface create info (VK_KHR_xlib_surface), zero X11 header dependency.
struct VkXlibSurfaceCreateInfoKHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    void* dpy = nullptr;
    unsigned long window = 0;
};

// Minimal Wayland surface create info (VK_KHR_wayland_surface), zero Wayland header dependency.
struct VkWaylandSurfaceCreateInfoKHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    void* display = nullptr;
    void* surface = nullptr;
};

struct VkExtent2D {
    uint32_t width = 0;
    uint32_t height = 0;
};

struct VkSwapchainCreateInfoKHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    VkSurfaceKHR surface = nullptr;
    uint32_t minImageCount = 0;
    uint32_t imageFormat = 0;
    uint32_t imageColorSpace = 0;
    VkExtent2D imageExtent{};
    uint32_t imageArrayLayers = 1;
    uint32_t imageUsage = 0;
    uint32_t imageSharingMode = 0;
    uint32_t queueFamilyIndexCount = 0;
    const uint32_t* pQueueFamilyIndices = nullptr;
    uint32_t preTransform = 0;
    uint32_t compositeAlpha = 0;
    uint32_t presentMode = 0;
    VkBool32 clipped = 1;
    VkSwapchainKHR oldSwapchain = nullptr;
};

struct VkPresentInfoKHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t waitSemaphoreCount = 0;
    const VkSemaphore* pWaitSemaphores = nullptr;
    uint32_t swapchainCount = 0;
    const VkSwapchainKHR* pSwapchains = nullptr;
    const uint32_t* pImageIndices = nullptr;
    VkResult* pResults = nullptr;
};

// The clear value of a render pass attachment (the console's clear colour
// or its depth value).
struct VkClearValue {
    union {
        float color[4];
        struct {
            float depth;
            uint32_t stencil;
        } depth_stencil;
    } value{};
};

// One attachment of a render pass.
struct VkRenderingAttachmentInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkImageView imageView = nullptr;
    uint32_t imageLayout = 0;
    uint32_t resolveMode = 0;
    VkImageView resolveImageView = nullptr;
    uint32_t resolveImageLayout = 0;
    uint32_t loadOp = 0;
    uint32_t storeOp = 0;
    VkClearValue clearValue{};
};

// The render area of a render pass.
struct VkRenderingInfo {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t flags = 0;
    VkRect2D renderArea{};
    uint32_t layerCount = 1;
    uint32_t viewMask = 0;
    uint32_t colorAttachmentCount = 0;
    const VkRenderingAttachmentInfo* pColorAttachments = nullptr;
    const VkRenderingAttachmentInfo* pDepthAttachment = nullptr;
    const VkRenderingAttachmentInfo* pStencilAttachment = nullptr;
};

struct VkImageSubresourceLayers {
    uint32_t aspectMask = 0;
    uint32_t mipLevel = 0;
    uint32_t baseArrayLayer = 0;
    uint32_t layerCount = 1;
};

struct VkOffset3D {
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
};

struct VkExtent3D {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1;
};

struct VkBufferImageCopy {
    VkDeviceSize bufferOffset = 0;
    uint32_t bufferRowLength = 0;
    uint32_t bufferImageHeight = 0;
    VkImageSubresourceLayers imageSubresource{};
    VkOffset3D imageOffset{};
    VkExtent3D imageExtent{};
};

// The surface capabilities a swap chain is created inside of.
struct VkSurfaceCapabilitiesKHR {
    uint32_t minImageCount = 0;
    uint32_t maxImageCount = 0;
    uint32_t currentExtent[2] = {0, 0};
    uint32_t minImageExtent[2] = {0, 0};
    uint32_t maxImageExtent[2] = {0, 0};
    uint32_t maxImageArrayLayers = 1;
    uint32_t supportedTransforms = 0;
    uint32_t currentTransform = 0;
    uint32_t supportedCompositeAlpha = 0;
    uint32_t supportedUsageFlags = 0;
};

// Issue #1006: VK_EXT_hdr_metadata, VK_KHR_present_wait/present_id and
// VK_EXT_present_timing structures, laid out as the specification defines them.
struct VkXYColorEXT {
    float x = 0.0f;
    float y = 0.0f;
};

struct VkHdrMetadataEXT {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkXYColorEXT displayPrimaryRed{};
    VkXYColorEXT displayPrimaryGreen{};
    VkXYColorEXT displayPrimaryBlue{};
    VkXYColorEXT whitePoint{};
    float maxLuminance = 0.0f;
    float minLuminance = 0.0f;
    float maxContentLightLevel = 0.0f;
    float maxFrameAverageLightLevel = 0.0f;
};

struct VkPhysicalDevicePresentIdFeaturesKHR {
    uint32_t sType = 0;
    void* pNext = nullptr;
    VkBool32 presentId = 0;
};

struct VkPhysicalDevicePresentWaitFeaturesKHR {
    uint32_t sType = 0;
    void* pNext = nullptr;
    VkBool32 presentWait = 0;
};

struct VkPhysicalDevicePresentId2FeaturesKHR {
    uint32_t sType = 0;
    void* pNext = nullptr;
    VkBool32 presentId2 = 0;
};

struct VkPresentIdKHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t swapchainCount = 0;
    const uint64_t* pPresentIds = nullptr;
};

struct VkPresentId2KHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t swapchainCount = 0;
    const uint64_t* pPresentIds = nullptr;
};

struct VkPhysicalDevicePresentTimingFeaturesEXT {
    uint32_t sType = 0;
    void* pNext = nullptr;
    VkBool32 presentTiming = 0;
    VkBool32 presentAtAbsoluteTime = 0;
    VkBool32 presentAtRelativeTime = 0;
};

using VkPresentStageFlagsEXT = uint32_t;
using VkPresentTimingInfoFlagsEXT = uint32_t;
using VkPastPresentationTimingFlagsEXT = uint32_t;
using VkTimeDomainKHR = int32_t;

struct VkPresentTimingSurfaceCapabilitiesEXT {
    uint32_t sType = 0;
    void* pNext = nullptr;
    VkBool32 presentTimingSupported = 0;
    VkBool32 presentAtAbsoluteTimeSupported = 0;
    VkBool32 presentAtRelativeTimeSupported = 0;
    VkPresentStageFlagsEXT presentStageQueries = 0;
};

struct VkPresentStageTimeEXT {
    VkPresentStageFlagsEXT stage = 0;
    uint64_t time = 0;
};

struct VkPastPresentationTimingInfoEXT {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkPastPresentationTimingFlagsEXT flags = 0;
    VkSwapchainKHR swapchain = nullptr;
};

struct VkPastPresentationTimingEXT {
    uint32_t sType = 0;
    void* pNext = nullptr;
    uint64_t presentId = 0;
    uint64_t targetTime = 0;
    uint32_t presentStageCount = 0;
    VkPresentStageTimeEXT* pPresentStages = nullptr;
    VkTimeDomainKHR timeDomain = 0;
    uint64_t timeDomainId = 0;
    VkBool32 reportComplete = 0;
};

struct VkPastPresentationTimingPropertiesEXT {
    uint32_t sType = 0;
    void* pNext = nullptr;
    uint64_t timingPropertiesCounter = 0;
    uint64_t timeDomainsCounter = 0;
    uint32_t presentationTimingCount = 0;
    VkPastPresentationTimingEXT* pPresentationTimings = nullptr;
};

struct VkPresentTimingInfoEXT {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkPresentTimingInfoFlagsEXT flags = 0;
    uint64_t targetTime = 0;
    uint64_t timeDomainId = 0;
    VkPresentStageFlagsEXT presentStageQueries = 0;
    VkPresentStageFlagsEXT targetTimeDomainPresentStage = 0;
};

struct VkPresentTimingsInfoEXT {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    uint32_t swapchainCount = 0;
    const VkPresentTimingInfoEXT* pTimingInfos = nullptr;
};

struct VkSwapchainTimingPropertiesEXT {
    uint32_t sType = 0;
    void* pNext = nullptr;
    uint64_t refreshDuration = 0;
    uint64_t refreshInterval = 0;
};

struct VkSwapchainTimeDomainPropertiesEXT {
    uint32_t sType = 0;
    void* pNext = nullptr;
    uint32_t timeDomainCount = 0;
    VkTimeDomainKHR* pTimeDomains = nullptr;
    uint64_t* pTimeDomainIds = nullptr;
};

struct VkPhysicalDeviceSurfaceInfo2KHR {
    uint32_t sType = 0;
    const void* pNext = nullptr;
    VkSurfaceKHR surface = nullptr;
};

struct VkSurfaceCapabilities2KHR {
    uint32_t sType = 0;
    void* pNext = nullptr;
    VkSurfaceCapabilitiesKHR surfaceCapabilities{};
};

// --- ABI guards ---
//
// These structures are passed straight to the ICD, which reads them with the
// official layout. A member that is missing, out of order or of the wrong size
// does not fail at compile time: it shifts everything after it and the driver
// reads a pointer that is not a pointer. The offsets below are the values the
// Vulkan specification layout produces on a 64-bit build, checked against the
// official headers, so the next edit that moves a member breaks the build here
// instead of faulting inside the driver.
#if defined(_WIN64) || defined(__LP64__) || defined(__x86_64__)
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pStages) == 24, "ABI: pStages");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pVertexInputState) == 32,
              "ABI: pVertexInputState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pInputAssemblyState) == 40,
              "ABI: pInputAssemblyState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pTessellationState) == 48,
              "ABI: pTessellationState is required between the input assembly and the "
              "viewport state, even when the pipeline has no tessellation stage");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pViewportState) == 56,
              "ABI: pViewportState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pRasterizationState) == 64,
              "ABI: pRasterizationState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pMultisampleState) == 72,
              "ABI: pMultisampleState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pDepthStencilState) == 80,
              "ABI: pDepthStencilState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pColorBlendState) == 88,
              "ABI: pColorBlendState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, pDynamicState) == 96,
              "ABI: pDynamicState");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, layout) == 104, "ABI: layout");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, renderPass) == 112, "ABI: renderPass");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, subpass) == 120, "ABI: subpass");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, basePipelineHandle) == 128,
              "ABI: basePipelineHandle");
static_assert(offsetof(VkGraphicsPipelineCreateInfo, basePipelineIndex) == 136,
              "ABI: basePipelineIndex");
static_assert(sizeof(VkGraphicsPipelineCreateInfo) == 144, "ABI: VkGraphicsPipelineCreateInfo");

static_assert(offsetof(VkComputePipelineCreateInfo, layout) == 72, "ABI: compute layout");
static_assert(offsetof(VkComputePipelineCreateInfo, basePipelineHandle) == 80,
              "ABI: compute basePipelineHandle");
static_assert(sizeof(VkComputePipelineCreateInfo) == 96, "ABI: VkComputePipelineCreateInfo");

static_assert(offsetof(VkImageCreateInfo, initialLayout) == 80, "ABI: initialLayout");
static_assert(sizeof(VkImageCreateInfo) == 88, "ABI: VkImageCreateInfo");
static_assert(offsetof(VkImageViewCreateInfo, subresourceRange) == 56, "ABI: image view range");
static_assert(sizeof(VkImageViewCreateInfo) == 80, "ABI: VkImageViewCreateInfo");
static_assert(sizeof(VkSamplerCreateInfo) == 80, "ABI: VkSamplerCreateInfo");
static_assert(offsetof(VkShaderModuleCreateInfo, pCode) == 32, "ABI: shader pCode");
static_assert(offsetof(VkPipelineShaderStageCreateInfo, pSpecializationInfo) == 40,
              "ABI: pSpecializationInfo");
static_assert(sizeof(VkPipelineShaderStageCreateInfo) == 48, "ABI: shader stage");
static_assert(sizeof(VkPipelineVertexInputStateCreateInfo) == 48, "ABI: vertex input state");
static_assert(sizeof(VkPipelineViewportStateCreateInfo) == 48, "ABI: viewport state");
static_assert(offsetof(VkPipelineRasterizationStateCreateInfo, lineWidth) == 56,
              "ABI: rasterization lineWidth");
static_assert(sizeof(VkPipelineRasterizationStateCreateInfo) == 64, "ABI: rasterization state");
static_assert(sizeof(VkPipelineMultisampleStateCreateInfo) == 48, "ABI: multisample state");
static_assert(offsetof(VkPipelineDepthStencilStateCreateInfo, depthBoundsMax) == 100,
              "ABI: depth bounds");
static_assert(sizeof(VkPipelineDepthStencilStateCreateInfo) == 104, "ABI: depth stencil state");
static_assert(sizeof(VkPipelineColorBlendAttachmentState) == 32, "ABI: blend attachment");
static_assert(offsetof(VkPipelineColorBlendStateCreateInfo, blendConstants) == 40,
              "ABI: blend constants");
static_assert(sizeof(VkPipelineColorBlendStateCreateInfo) == 56, "ABI: color blend state");
static_assert(sizeof(VkPipelineDynamicStateCreateInfo) == 32, "ABI: dynamic state");
static_assert(sizeof(VkPushConstantRange) == 12, "ABI: push constant range");
static_assert(sizeof(VkPipelineLayoutCreateInfo) == 48, "ABI: pipeline layout");
static_assert(sizeof(VkWriteDescriptorSet) == 64, "ABI: write descriptor set");
static_assert(sizeof(VkBufferCreateInfo) == 56, "ABI: VkBufferCreateInfo");
static_assert(sizeof(VkMemoryBarrier) == 24, "ABI: VkMemoryBarrier");
static_assert(sizeof(VkImageMemoryBarrier) == 72, "ABI: VkImageMemoryBarrier");
static_assert(sizeof(VkMemoryBarrier2) == 48, "ABI: VkMemoryBarrier2");
static_assert(sizeof(VkBufferMemoryBarrier2) == 80, "ABI: VkBufferMemoryBarrier2");
static_assert(sizeof(VkImageMemoryBarrier2) == 96, "ABI: VkImageMemoryBarrier2");
static_assert(sizeof(VkDependencyInfo) == 64, "ABI: VkDependencyInfo");
static_assert(sizeof(VkSemaphoreSubmitInfo) == 48, "ABI: VkSemaphoreSubmitInfo");
static_assert(sizeof(VkCommandBufferSubmitInfo) == 32, "ABI: VkCommandBufferSubmitInfo");
static_assert(sizeof(VkSubmitInfo2) == 64, "ABI: VkSubmitInfo2");
static_assert(sizeof(VkSemaphoreTypeCreateInfo) == 32, "ABI: VkSemaphoreTypeCreateInfo");
static_assert(sizeof(VkSemaphoreSignalInfo) == 32, "ABI: VkSemaphoreSignalInfo");
static_assert(sizeof(VkSemaphoreWaitInfo) == 40, "ABI: VkSemaphoreWaitInfo");
static_assert(sizeof(VkPhysicalDeviceSynchronization2Features) == 24,
              "ABI: VkPhysicalDeviceSynchronization2Features");
static_assert(sizeof(VkPhysicalDeviceTimelineSemaphoreFeatures) == 24,
              "ABI: VkPhysicalDeviceTimelineSemaphoreFeatures");
static_assert(sizeof(VkSparseMemoryBind) == 40, "ABI: VkSparseMemoryBind");
static_assert(sizeof(VkSparseBufferMemoryBindInfo) == 24, "ABI: VkSparseBufferMemoryBindInfo");
static_assert(sizeof(VkBindSparseInfo) == 96, "ABI: VkBindSparseInfo");
static_assert(sizeof(VkBufferImageCopy) == 56, "ABI: VkBufferImageCopy");
static_assert(sizeof(VkRenderingAttachmentInfo) == 72, "ABI: VkRenderingAttachmentInfo");
static_assert(sizeof(VkRenderingInfo) == 72, "ABI: VkRenderingInfo");
static_assert(offsetof(VkPipelineRenderingCreateInfo, stencilAttachmentFormat) == 36,
              "ABI: stencil attachment format");
static_assert(sizeof(VkPipelineRenderingCreateInfo) == 40, "ABI: VkPipelineRenderingCreateInfo");
static_assert(offsetof(VkSwapchainCreateInfoKHR, oldSwapchain) == 96, "ABI: oldSwapchain");
static_assert(sizeof(VkSwapchainCreateInfoKHR) == 104, "ABI: VkSwapchainCreateInfoKHR");
static_assert(sizeof(VkPresentInfoKHR) == 64, "ABI: VkPresentInfoKHR");
static_assert(sizeof(VkSurfaceCapabilitiesKHR) == 52, "ABI: VkSurfaceCapabilitiesKHR");
static_assert(sizeof(VkPhysicalDeviceBufferDeviceAddressFeatures) == 32,
              "ABI: VkPhysicalDeviceBufferDeviceAddressFeatures");
static_assert(offsetof(VkPhysicalDeviceBufferDeviceAddressFeatures, bufferDeviceAddress) == 16,
              "ABI: bufferDeviceAddress");
static_assert(sizeof(VkBufferDeviceAddressInfo) == 24,
              "ABI: VkBufferDeviceAddressInfo");
static_assert(offsetof(VkBufferDeviceAddressInfo, buffer) == 16,
              "ABI: VkBufferDeviceAddressInfo buffer");
static_assert(sizeof(VkPhysicalDeviceDescriptorBufferPropertiesEXT) == 256,
              "ABI: VkPhysicalDeviceDescriptorBufferPropertiesEXT");
static_assert(offsetof(VkPhysicalDeviceDescriptorBufferPropertiesEXT,
                        descriptorBufferOffsetAlignment) == 32,
              "ABI: descriptorBufferOffsetAlignment");
static_assert(offsetof(VkPhysicalDeviceDescriptorBufferPropertiesEXT, samplerDescriptorSize) ==
                  104,
              "ABI: samplerDescriptorSize");
static_assert(offsetof(VkPhysicalDeviceDescriptorBufferPropertiesEXT,
                        storageBufferDescriptorSize) == 184,
              "ABI: storageBufferDescriptorSize");
static_assert(offsetof(VkPhysicalDeviceDescriptorBufferPropertiesEXT,
                        descriptorBufferAddressSpaceSize) == 248,
              "ABI: descriptorBufferAddressSpaceSize");
static_assert(sizeof(VkPhysicalDeviceDescriptorBufferFeaturesEXT) == 32,
              "ABI: VkPhysicalDeviceDescriptorBufferFeaturesEXT");
static_assert(offsetof(VkPhysicalDeviceDescriptorBufferFeaturesEXT,
                        descriptorBufferPushDescriptors) == 28,
              "ABI: descriptorBufferPushDescriptors");
static_assert(sizeof(VkPhysicalDevicePushDescriptorPropertiesKHR) == 24,
              "ABI: VkPhysicalDevicePushDescriptorPropertiesKHR");
static_assert(offsetof(VkPhysicalDevicePushDescriptorPropertiesKHR, maxPushDescriptors) == 16,
              "ABI: maxPushDescriptors");
static_assert(sizeof(VkDescriptorAddressInfoEXT) == 40,
              "ABI: VkDescriptorAddressInfoEXT");
static_assert(offsetof(VkDescriptorAddressInfoEXT, address) == 16,
              "ABI: DescriptorAddressInfo address");
static_assert(offsetof(VkDescriptorAddressInfoEXT, range) == 24,
              "ABI: DescriptorAddressInfo range");
static_assert(offsetof(VkDescriptorAddressInfoEXT, format) == 32,
              "ABI: DescriptorAddressInfo format");
static_assert(sizeof(VkDescriptorGetInfoEXT) == 32, "ABI: VkDescriptorGetInfoEXT");
static_assert(offsetof(VkDescriptorGetInfoEXT, type) == 16, "ABI: DescriptorGetInfo type");
static_assert(offsetof(VkDescriptorGetInfoEXT, data) == 24, "ABI: DescriptorGetInfo data");
static_assert(sizeof(VkDescriptorBufferBindingInfoEXT) == 32,
              "ABI: VkDescriptorBufferBindingInfoEXT");
static_assert(offsetof(VkDescriptorBufferBindingInfoEXT, address) == 16,
              "ABI: DescriptorBufferBinding address");
static_assert(offsetof(VkDescriptorBufferBindingInfoEXT, usage) == 24,
              "ABI: DescriptorBufferBinding usage");
static_assert(offsetof(VkPhysicalDeviceProperties2, properties) == 16,
              "ABI: VkPhysicalDeviceProperties2 properties");
static_assert(offsetof(VkHdrMetadataEXT, displayPrimaryRed) == 16, "ABI: hdr red");
static_assert(offsetof(VkHdrMetadataEXT, whitePoint) == 40, "ABI: hdr white point");
static_assert(offsetof(VkHdrMetadataEXT, maxLuminance) == 48, "ABI: hdr max luminance");
static_assert(sizeof(VkHdrMetadataEXT) == 64, "ABI: VkHdrMetadataEXT");
static_assert(sizeof(VkPhysicalDevicePresentIdFeaturesKHR) == 24,
              "ABI: VkPhysicalDevicePresentIdFeaturesKHR");
static_assert(sizeof(VkPhysicalDevicePresentWaitFeaturesKHR) == 24,
              "ABI: VkPhysicalDevicePresentWaitFeaturesKHR");
static_assert(sizeof(VkPhysicalDevicePresentId2FeaturesKHR) == 24,
              "ABI: VkPhysicalDevicePresentId2FeaturesKHR");
static_assert(sizeof(VkPhysicalDevicePresentTimingFeaturesEXT) == 32,
              "ABI: VkPhysicalDevicePresentTimingFeaturesEXT");
static_assert(offsetof(VkPresentIdKHR, pPresentIds) == 24, "ABI: present id list");
static_assert(sizeof(VkPresentIdKHR) == 32, "ABI: VkPresentIdKHR");
static_assert(sizeof(VkPresentId2KHR) == 32, "ABI: VkPresentId2KHR");
static_assert(offsetof(VkPresentTimingInfoEXT, targetTime) == 24,
              "ABI: present timing target time");
static_assert(offsetof(VkPresentTimingInfoEXT, presentStageQueries) == 40,
              "ABI: present timing stages");
static_assert(sizeof(VkPresentTimingInfoEXT) == 48, "ABI: VkPresentTimingInfoEXT");
static_assert(sizeof(VkPresentTimingsInfoEXT) == 32, "ABI: VkPresentTimingsInfoEXT");
static_assert(sizeof(VkPresentStageTimeEXT) == 16, "ABI: VkPresentStageTimeEXT");
static_assert(sizeof(VkPastPresentationTimingInfoEXT) == 32,
              "ABI: VkPastPresentationTimingInfoEXT");
static_assert(offsetof(VkPastPresentationTimingEXT, pPresentStages) == 40,
              "ABI: past timing stages");
static_assert(offsetof(VkPastPresentationTimingEXT, timeDomainId) == 56,
              "ABI: past timing domain");
static_assert(sizeof(VkPastPresentationTimingEXT) == 72,
              "ABI: VkPastPresentationTimingEXT");
static_assert(sizeof(VkPastPresentationTimingPropertiesEXT) == 48,
              "ABI: VkPastPresentationTimingPropertiesEXT");
static_assert(sizeof(VkSwapchainTimingPropertiesEXT) == 32,
              "ABI: VkSwapchainTimingPropertiesEXT");
static_assert(sizeof(VkSwapchainTimeDomainPropertiesEXT) == 40,
              "ABI: VkSwapchainTimeDomainPropertiesEXT");
static_assert(sizeof(VkPresentTimingSurfaceCapabilitiesEXT) == 32,
              "ABI: VkPresentTimingSurfaceCapabilitiesEXT");
static_assert(sizeof(VkPhysicalDeviceSurfaceInfo2KHR) == 24,
              "ABI: VkPhysicalDeviceSurfaceInfo2KHR");
static_assert(offsetof(VkSurfaceCapabilities2KHR, surfaceCapabilities) == 16,
              "ABI: surface capabilities 2");
static_assert(sizeof(VkSurfaceCapabilities2KHR) == 72,
              "ABI: VkSurfaceCapabilities2KHR");
#endif

using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkDevice, const char*);
using PFN_vkCreateImage = VkResult(VKAPI_PTR*)(VkDevice, const VkImageCreateInfo*, const void*, VkImage*);
using PFN_vkDestroyImage = void(VKAPI_PTR*)(VkDevice, VkImage, const void*);
using PFN_vkCreateImageView = VkResult(VKAPI_PTR*)(VkDevice, const VkImageViewCreateInfo*, const void*, VkImageView*);
using PFN_vkDestroyImageView = void(VKAPI_PTR*)(VkDevice, VkImageView, const void*);
using PFN_vkGetImageMemoryRequirements = void(VKAPI_PTR*)(VkDevice, VkImage, VkMemoryRequirements*);
using PFN_vkBindImageMemory = VkResult(VKAPI_PTR*)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
using PFN_vkCreateSampler = VkResult(VKAPI_PTR*)(VkDevice, const VkSamplerCreateInfo*, const void*, VkSampler*);
using PFN_vkDestroySampler = void(VKAPI_PTR*)(VkDevice, VkSampler, const void*);
using PFN_vkCreateShaderModule = VkResult(VKAPI_PTR*)(VkDevice, const VkShaderModuleCreateInfo*, const void*, VkShaderModule*);
using PFN_vkDestroyShaderModule = void(VKAPI_PTR*)(VkDevice, VkShaderModule, const void*);
using PFN_vkCreateGraphicsPipelines = VkResult(VKAPI_PTR*)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*, const void*, VkPipeline*);
using PFN_vkCreateComputePipelines = VkResult(VKAPI_PTR*)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*, const void*, VkPipeline*);
using PFN_vkDestroyPipeline = void(VKAPI_PTR*)(VkDevice, VkPipeline, const void*);
using PFN_vkCreatePipelineLayout = VkResult(VKAPI_PTR*)(VkDevice, const VkPipelineLayoutCreateInfo*, const void*, VkPipelineLayout*);
using PFN_vkDestroyPipelineLayout = void(VKAPI_PTR*)(VkDevice, VkPipelineLayout, const void*);
using PFN_vkCreateDescriptorSetLayout = VkResult(VKAPI_PTR*)(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const void*, VkDescriptorSetLayout*);
using PFN_vkDestroyDescriptorSetLayout = void(VKAPI_PTR*)(VkDevice, VkDescriptorSetLayout, const void*);
using PFN_vkCreateDescriptorPool = VkResult(VKAPI_PTR*)(VkDevice, const VkDescriptorPoolCreateInfo*, const void*, VkDescriptorPool*);
using PFN_vkDestroyDescriptorPool = void(VKAPI_PTR*)(VkDevice, VkDescriptorPool, const void*);
using PFN_vkAllocateDescriptorSets = VkResult(VKAPI_PTR*)(VkDevice, const VkDescriptorSetAllocateInfo*, VkDescriptorSet*);
using PFN_vkFreeDescriptorSets = VkResult(VKAPI_PTR*)(VkDevice, VkDescriptorPool, uint32_t, const VkDescriptorSet*);
using PFN_vkUpdateDescriptorSets = void(VKAPI_PTR*)(VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const void*);
using PFN_vkCreateSemaphore = VkResult(VKAPI_PTR*)(VkDevice, const VkSemaphoreCreateInfo*, const void*, VkSemaphore*);
using PFN_vkDestroySemaphore = void(VKAPI_PTR*)(VkDevice, VkSemaphore, const void*);
using PFN_vkCmdPipelineBarrier = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*);
using PFN_vkCmdPipelineBarrier2 = void(VKAPI_PTR*)(VkCommandBuffer, const VkDependencyInfo*);
using PFN_vkQueueSubmit2 = VkResult(VKAPI_PTR*)(VkQueue, uint32_t, const VkSubmitInfo2*, VkFence);
using PFN_vkGetSemaphoreCounterValue = VkResult(VKAPI_PTR*)(VkDevice, VkSemaphore, uint64_t*);
using PFN_vkWaitSemaphores = VkResult(VKAPI_PTR*)(VkDevice, const VkSemaphoreWaitInfo*, uint64_t);
using PFN_vkSignalSemaphore = VkResult(VKAPI_PTR*)(VkDevice, const VkSemaphoreSignalInfo*);
using PFN_vkCmdBindPipeline = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, VkPipeline);
using PFN_vkCmdBindDescriptorSets = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, const uint32_t*);
using PFN_vkCmdSetViewport = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport*);
using PFN_vkCmdSetScissor = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D*);
using PFN_vkCmdBindVertexBuffers = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*);
using PFN_vkCmdBindIndexBuffer = void(VKAPI_PTR*)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t);
using PFN_vkCmdDraw = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
using PFN_vkCmdDrawIndexed = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
using PFN_vkCmdDispatch = void(VKAPI_PTR*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
using PFN_vkCmdDispatchIndirect = void(VKAPI_PTR*)(VkCommandBuffer, VkBuffer, VkDeviceSize);
using PFN_vkCmdDrawIndirect = void(VKAPI_PTR*)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
using PFN_vkCmdDrawIndexedIndirect = void(VKAPI_PTR*)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
using PFN_vkCmdPushConstants = void(VKAPI_PTR*)(VkCommandBuffer, VkPipelineLayout, uint32_t, uint32_t, uint32_t, const void*);
using PFN_vkDestroySurfaceKHR = void(VKAPI_PTR*)(VkInstance, VkSurfaceKHR, const void*);
using PFN_vkCreateSurfaceKHR = VkResult(VKAPI_PTR*)(VkInstance, const VkSurfaceKHRCreateInfo*, const void*, VkSurfaceKHR*);
using PFN_vkCreateXlibSurfaceKHR = VkResult(VKAPI_PTR*)(VkInstance, const VkXlibSurfaceCreateInfoKHR*, const void*, VkSurfaceKHR*);
using PFN_vkCreateWaylandSurfaceKHR = VkResult(VKAPI_PTR*)(VkInstance, const VkWaylandSurfaceCreateInfoKHR*, const void*, VkSurfaceKHR*);
using PFN_vkGetPhysicalDeviceSurfaceSupportKHR = VkResult(VKAPI_PTR*)(VkPhysicalDevice, uint32_t,
                                                                    VkSurfaceKHR, VkBool32*);
using PFN_vkGetPhysicalDeviceSurfaceFormatsKHR = VkResult(VKAPI_PTR*)(VkPhysicalDevice, VkSurfaceKHR, uint32_t*, VkSurfaceFormatKHR*);
using PFN_vkGetPhysicalDeviceSurfacePresentModesKHR = VkResult(VKAPI_PTR*)(VkPhysicalDevice, VkSurfaceKHR, uint32_t*, VkPresentModeKHR*);
using PFN_vkCreateSwapchainKHR = VkResult(VKAPI_PTR*)(VkDevice, const VkSwapchainCreateInfoKHR*, const void*, VkSwapchainKHR*);
using PFN_vkDestroySwapchainKHR = void(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, const void*);
using PFN_vkGetSwapchainImagesKHR = VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, uint32_t*, VkImage*);
using PFN_vkAcquireNextImageKHR = VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*);
using PFN_vkQueuePresentKHR = VkResult(VKAPI_PTR*)(VkQueue, const VkPresentInfoKHR*);
using PFN_vkSetHdrMetadataEXT = void(VKAPI_PTR*)(VkDevice, uint32_t,
                                               const VkSwapchainKHR*, const VkHdrMetadataEXT*);
using PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR =
    VkResult(VKAPI_PTR*)(VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR*,
                         VkSurfaceCapabilities2KHR*);
using PFN_vkWaitForPresentKHR = VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, uint64_t,
                                                 uint64_t);
using PFN_vkSetSwapchainPresentTimingQueueSizeEXT =
    VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, uint32_t);
using PFN_vkGetSwapchainTimingPropertiesEXT =
    VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, VkSwapchainTimingPropertiesEXT*, uint64_t*);
using PFN_vkGetSwapchainTimeDomainPropertiesEXT =
    VkResult(VKAPI_PTR*)(VkDevice, VkSwapchainKHR, VkSwapchainTimeDomainPropertiesEXT*,
                         uint64_t*);
using PFN_vkGetPastPresentationTimingEXT =
    VkResult(VKAPI_PTR*)(VkDevice, const VkPastPresentationTimingInfoEXT*,
                         VkPastPresentationTimingPropertiesEXT*);
using PFN_vkCmdBeginRendering = void(VKAPI_PTR*)(VkCommandBuffer, const VkRenderingInfo*);
using PFN_vkCmdEndRendering = void(VKAPI_PTR*)(VkCommandBuffer);
using PFN_vkCmdCopyImageToBuffer = void(VKAPI_PTR*)(VkCommandBuffer, VkImage, uint32_t,
                                                   VkBuffer, uint32_t, const VkBufferImageCopy*);
using PFN_vkGetPhysicalDeviceSurfaceSupportKHR = VkResult(VKAPI_PTR*)(VkPhysicalDevice, uint32_t,
                                                                    VkSurfaceKHR, VkBool32*);
using PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR =
    VkResult(VKAPI_PTR*)(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR*);
using PFN_vkGetPhysicalDeviceSurfaceFormatsKHR =
    VkResult(VKAPI_PTR*)(VkPhysicalDevice, VkSurfaceKHR, uint32_t*, VkSurfaceFormatKHR*);

int32_t FindMemoryType(VkPhysicalDevice physical_device,
                       PFN_vkGetPhysicalDeviceMemoryProperties get_props, uint32_t type_bits,
                       VkFlags required, VkFlags preferred);

}  // namespace

struct VulkanBackend::Impl {
#if defined(_WIN32)
    HMODULE loader = nullptr;
    HMODULE vkd3d = nullptr;
#else
    void* loader = nullptr;
    void* vkd3d = nullptr;
#endif
    PFN_vkGetInstanceProcAddr get_instance_proc = nullptr;
    VkInstance instance = nullptr;
    VkPhysicalDevice physical_device = nullptr;
    VkDevice device = nullptr;
    VkQueue queue = nullptr;
    uint32_t queue_family = 0;

    PFN_vkDestroyInstance destroy_instance = nullptr;
    PFN_vkDestroyDevice destroy_device = nullptr;
    PFN_vkCreateCommandPool create_cmd_pool = nullptr;
    PFN_vkDestroyCommandPool destroy_cmd_pool = nullptr;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs = nullptr;
    PFN_vkFreeCommandBuffers free_cmd_bufs = nullptr;
    PFN_vkBeginCommandBuffer begin_cmd_buf = nullptr;
    PFN_vkEndCommandBuffer end_cmd_buf = nullptr;
    PFN_vkCreateFence create_fence = nullptr;
    PFN_vkDestroyFence destroy_fence = nullptr;
    PFN_vkWaitForFences wait_for_fences = nullptr;
    PFN_vkQueueSubmit queue_submit = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props = nullptr;
    PFN_vkCreateBuffer create_buffer = nullptr;
    PFN_vkDestroyBuffer destroy_buffer = nullptr;
    PFN_vkGetBufferMemoryRequirements get_buf_mem_reqs = nullptr;
    PFN_vkAllocateMemory alloc_mem = nullptr;
    PFN_vkFreeMemory free_mem = nullptr;
    PFN_vkBindBufferMemory bind_buf_mem = nullptr;
    PFN_vkMapMemory map_mem = nullptr;
    PFN_vkUnmapMemory unmap_mem = nullptr;
    PFN_vkCmdCopyBuffer cmd_copy_buffer = nullptr;
    PFN_vkGetDeviceProcAddr get_device_proc = nullptr;
    PFN_vkCreateImage create_image = nullptr;
    PFN_vkDestroyImage destroy_image = nullptr;
    PFN_vkCreateImageView create_image_view = nullptr;
    PFN_vkDestroyImageView destroy_image_view = nullptr;
    PFN_vkGetImageMemoryRequirements get_image_mem_reqs = nullptr;
    PFN_vkBindImageMemory bind_image_mem = nullptr;
    PFN_vkCreateSampler create_sampler = nullptr;
    PFN_vkDestroySampler destroy_sampler = nullptr;
    PFN_vkCreateShaderModule create_shader_module = nullptr;
    PFN_vkDestroyShaderModule destroy_shader_module = nullptr;
    PFN_vkCreateGraphicsPipelines create_graphics_pipelines = nullptr;
    PFN_vkCreateComputePipelines create_compute_pipelines = nullptr;
    PFN_vkDestroyPipeline destroy_pipeline = nullptr;
    PFN_vkCreatePipelineLayout create_pipeline_layout = nullptr;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout = nullptr;
    PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout = nullptr;
    PFN_vkCreateDescriptorPool create_descriptor_pool = nullptr;
    PFN_vkDestroyDescriptorPool destroy_descriptor_pool = nullptr;
    PFN_vkAllocateDescriptorSets allocate_descriptor_sets = nullptr;
    PFN_vkFreeDescriptorSets free_descriptor_sets = nullptr;
    PFN_vkUpdateDescriptorSets update_descriptor_sets = nullptr;
    PFN_vkCreateSemaphore create_semaphore = nullptr;
    PFN_vkDestroySemaphore destroy_semaphore = nullptr;
    PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = nullptr;
    PFN_vkCmdBindPipeline cmd_bind_pipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmd_bind_descriptor_sets = nullptr;
    PFN_vkCmdSetViewport cmd_set_viewport = nullptr;
    PFN_vkCmdSetScissor cmd_set_scissor = nullptr;
    PFN_vkCmdBindVertexBuffers cmd_bind_vertex_buffers = nullptr;
    PFN_vkCmdBindIndexBuffer cmd_bind_index_buffer = nullptr;
    PFN_vkCmdDraw cmd_draw = nullptr;
    PFN_vkCmdDrawIndexed cmd_draw_indexed = nullptr;
    PFN_vkCmdDispatch cmd_dispatch = nullptr;
    PFN_vkCmdDispatchIndirect cmd_dispatch_indirect = nullptr;
    PFN_vkCmdDrawIndirect cmd_draw_indirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect cmd_draw_indexed_indirect = nullptr;
    PFN_vkCmdPushConstants cmd_push_constants = nullptr;
    PFN_vkCreateSurfaceKHR create_surface = nullptr;
    PFN_vkDestroySurfaceKHR destroy_surface = nullptr;
    PFN_vkCreateXlibSurfaceKHR create_xlib_surface = nullptr;
    PFN_vkCreateWaylandSurfaceKHR create_wayland_surface = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes = nullptr;
    PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
    PFN_vkAcquireNextImageKHR acquire_next_image = nullptr;
    PFN_vkQueuePresentKHR queue_present = nullptr;
    PFN_vkCmdBeginRendering cmd_begin_rendering = nullptr;
    PFN_vkCmdEndRendering cmd_end_rendering = nullptr;
    PFN_vkCmdCopyImageToBuffer cmd_copy_image_to_buffer = nullptr;
    // Stage F60: the mesh dispatch command, from VK_EXT_mesh_shader.
    PFN_vkCmdDrawMeshTasksEXT cmd_draw_mesh_tasks = nullptr;
    // Stage F60: the dma-buf memory query, from VK_KHR_external_memory_fd.
    PFN_vkGetMemoryFdPropertiesKHR get_memory_fd_props = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_surface_support = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_surface_capabilities = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_surface_formats = nullptr;
    // Issue #1003: synchronization2 and timeline semaphore entry points.
    PFN_vkCmdPipelineBarrier2 cmd_pipeline_barrier2 = nullptr;
    PFN_vkQueueSubmit2 queue_submit2 = nullptr;
    PFN_vkGetSemaphoreCounterValue get_semaphore_counter_value = nullptr;
    PFN_vkWaitSemaphores wait_semaphores = nullptr;
    PFN_vkSignalSemaphore signal_semaphore = nullptr;
    VkSemaphore queue_timeline = nullptr;
    uint64_t queue_timeline_value = 0;
    // Issue #1004: descriptor-buffer and push-descriptor entry points.
    PFN_vkGetBufferDeviceAddress get_buffer_device_address = nullptr;
    PFN_vkGetDescriptorSetLayoutSizeEXT get_descriptor_layout_size = nullptr;
    PFN_vkGetDescriptorSetLayoutBindingOffsetEXT get_descriptor_layout_binding_offset = nullptr;
    PFN_vkGetDescriptorEXT get_descriptor = nullptr;
    PFN_vkCmdBindDescriptorBuffersEXT cmd_bind_descriptor_buffers = nullptr;
    PFN_vkCmdSetDescriptorBufferOffsetsEXT cmd_set_descriptor_buffer_offsets = nullptr;
    PFN_vkCmdPushDescriptorSetKHR cmd_push_descriptor_set = nullptr;
    gpu::vk::DescriptorBufferProperties descriptor_buffer_props;
    gpu::vk::SamplerDescriptorInterner sampler_interner;

    VkDeviceAddress BufferAddress(VkBuffer buffer) {
        if (!get_buffer_device_address || !device || !buffer) {
            return 0;
        }
        VkBufferDeviceAddressInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        info.buffer = buffer;
        return get_buffer_device_address(device, &info);
    }

    bool ResolveDescriptorBufferSlot(VkDescriptorSetLayout layout, uint64_t set_offset,
                                     uint32_t binding, uint32_t index,
                                     uint64_t descriptor_size, uint64_t buffer_size,
                                     uint64_t* out_offset) {
        if (!get_descriptor_layout_size || !get_descriptor_layout_binding_offset ||
            !layout || out_offset == nullptr || descriptor_size == 0) {
            return false;
        }
        VkDeviceSize layout_size = 0;
        get_descriptor_layout_size(device, layout, &layout_size);
        VkDeviceSize binding_offset = 0;
        get_descriptor_layout_binding_offset(device, layout, binding, &binding_offset);
        const gpu::vk::DescriptorBufferExtractionPlan plan =
            gpu::vk::PlanDescriptorBufferExtraction(layout_size, binding_offset,
                                                    descriptor_size, index);
        if (!plan.valid || set_offset > buffer_size || plan.bytes > buffer_size - set_offset) {
            return false;
        }
        if (plan.offset > buffer_size - set_offset - plan.bytes) {
            return false;
        }
        *out_offset = set_offset + plan.offset;
        return true;
    }

    // Issue #1005: sparse binding queue and entry point.
    VkQueue sparse_queue = nullptr;
    uint32_t sparse_queue_family = 0;
    PFN_vkQueueBindSparse queue_bind_sparse = nullptr;
    // Issue #1005: tiered memory sub-allocator state and counters.
    gpu::vk::VulkanSlabHeap card_heap;
    gpu::vk::VulkanSlabHeap rebar_heap;
    uint32_t card_memory_type = 0xFFFFFFFFu;
    uint32_t rebar_memory_type = 0xFFFFFFFFu;
    bool card_memory_type_valid = false;
    bool rebar_memory_type_valid = false;
    uint64_t suballocated_allocations = 0;
    uint64_t direct_allocations = 0;
    uint64_t trimmed_slabs = 0;
    uint64_t trimmed_bytes = 0;
    uint64_t sparse_bound_bytes = 0;
    // Issue #1061: one mutex guards both slab heaps and their allocation and
    // trim counters across concurrent allocate, free, trim and stats calls.
    mutable std::mutex heap_mutex;

    // Issue #1061: swapchain sync objects whose submit reached the queue but
    // whose fence wait timed out or failed. They may still be referenced by
    // the GPU, so they are destroyed only after a later wait sees the fence
    // signal, or at device teardown.
    struct RetiredSwapchainSync {
        VkFence fence = nullptr;
        VkSemaphore acquired = nullptr;
        VkSemaphore rendered = nullptr;
    };
    std::mutex retired_sync_mutex;
    std::vector<RetiredSwapchainSync> retired_sync;

    struct MemoryAllocation {
        void* memory = nullptr;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint32_t slab_index = 0;
        uint8_t pool = 0;
    };

    // Issue #1005/#1062: the slab switch is read at use, as the switch table
    // documents, so a run and the live stage can arm or disarm it between
    // allocations without recreating the device.
    bool SlabsEnabled() const {
        const char* value = std::getenv(gpu::vk::kVulkanMemorySlabsEnvVar);
        return value != nullptr && gpu::vk::VulkanMemorySlabsEnabledValue(value);
    }

    bool AllocateResourceMemory(bool host_visible, bool device_local,
                                const VkMemoryRequirements& reqs,
                                MemoryAllocation* out) {
        if (out == nullptr || reqs.size == 0) return false;
        const gpu::vk::VulkanMemoryPlan plan =
            gpu::vk::PlanVulkanMemory(SlabsEnabled(), host_visible, reqs.size);
        if (plan.use_slab && alloc_mem && free_mem) {
            std::lock_guard<std::mutex> heap_lock(heap_mutex);
            gpu::vk::VulkanSlabHeap* heap = nullptr;
            uint32_t type = 0xFFFFFFFFu;
            bool type_valid = false;
            uint8_t pool = 0;
            if (plan.tier == gpu::vk::VulkanMemoryTier::kReBarHostVisible) {
                heap = &rebar_heap;
                type = rebar_memory_type;
                type_valid = rebar_memory_type_valid;
                pool = 2;
            } else {
                heap = &card_heap;
                type = card_memory_type;
                type_valid = card_memory_type_valid;
                pool = 1;
            }
            if (heap != nullptr && type_valid && type < 32u &&
                (reqs.memoryTypeBits & (1u << type)) != 0 &&
                heap->SlabBytes() > 0 && reqs.size <= heap->SlabBytes() &&
                reqs.alignment <= heap->SlabBytes()) {
                gpu::vk::VulkanSlabAllocation allocation;
                bool allocated = heap->Allocate(reqs.size, reqs.alignment, &allocation);
                if (!allocated) {
                    const uint64_t capacity = heap->SlabBytes();
                    VkMemoryAllocateInfo slab_info{};
                    slab_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    slab_info.allocationSize = capacity;
                    slab_info.memoryTypeIndex = type;
                    VkDeviceMemory slab_memory = nullptr;
                    if (alloc_mem(device, &slab_info, nullptr, &slab_memory) == VK_SUCCESS &&
                        slab_memory != nullptr) {
                        uint32_t slab_index = 0;
                        const bool added =
                            heap->AddSlab(reinterpret_cast<void*>(slab_memory), capacity,
                                          &slab_index);
                        if (added) {
                            allocated = heap->Allocate(reqs.size, reqs.alignment, &allocation);
                        }
                        if (!allocated) {
                            if (added) {
                                const gpu::vk::VulkanSlabTrim trim = heap->Trim(0);
                                for (void* handle : trim.handles) {
                                    free_mem(device, static_cast<VkDeviceMemory>(handle), nullptr);
                                }
                            } else {
                                free_mem(device, slab_memory, nullptr);
                            }
                        }
                    }
                }
                if (allocated) {
                    out->memory = heap->SlabHandle(allocation.slab_index);
                    out->offset = allocation.offset;
                    out->size = allocation.size;
                    out->slab_index = allocation.slab_index;
                    out->pool = pool;
                    suballocated_allocations++;
                    return true;
                }
            }
        }
        if (!alloc_mem || !get_mem_props) return false;
        const VkFlags required = host_visible
                                     ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                     : 0u;
        const VkFlags preferred = device_local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0u;
        const int32_t mtype = FindMemoryType(physical_device, get_mem_props,
                                             reqs.memoryTypeBits, required, preferred);
        if (mtype < 0) return false;
        VkMemoryAllocateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        info.allocationSize = reqs.size;
        info.memoryTypeIndex = static_cast<uint32_t>(mtype);
        VkDeviceMemory memory = nullptr;
        if (alloc_mem(device, &info, nullptr, &memory) != VK_SUCCESS || !memory) {
            return false;
        }
        out->memory = memory;
        out->offset = 0;
        out->size = reqs.size;
        out->slab_index = 0;
        out->pool = 0;
        {
            std::lock_guard<std::mutex> heap_lock(heap_mutex);
            direct_allocations++;
        }
        return true;
    }

    void FreeResourceMemory(void* memory, uint64_t offset, uint64_t size,
                            uint32_t slab_index, uint8_t pool) {
        if (memory == nullptr) return;
        if (pool == 0) {
            if (device && free_mem) {
                free_mem(device, static_cast<VkDeviceMemory>(memory), nullptr);
            }
            return;
        }
        gpu::vk::VulkanSlabAllocation allocation;
        allocation.slab_index = slab_index;
        allocation.offset = offset;
        allocation.size = size;
        std::lock_guard<std::mutex> heap_lock(heap_mutex);
        if (pool == 2) {
            rebar_heap.Free(allocation);
        } else {
            card_heap.Free(allocation);
        }
    }

    // Issue #1061: defer destruction of sync objects that may still be in
    // flight on the GPU after a timed-out or failed fence wait.
    void RetireSwapchainSync(VkFence fence, VkSemaphore acquired, VkSemaphore rendered) {
        std::lock_guard<std::mutex> lock(retired_sync_mutex);
        retired_sync.push_back(RetiredSwapchainSync{fence, acquired, rendered});
    }

    // Destroys retired sync objects whose fence has signaled. Entries still in
    // flight stay retired unless destroy_unsignaled is set (device teardown).
    void ReapRetiredSwapchainSync(uint64_t timeout_ns, bool destroy_unsignaled) {
        std::vector<RetiredSwapchainSync> pending;
        {
            std::lock_guard<std::mutex> lock(retired_sync_mutex);
            pending.swap(retired_sync);
        }
        for (const RetiredSwapchainSync& entry : pending) {
            bool signaled = true;
            if (entry.fence != nullptr && device != nullptr && wait_for_fences != nullptr) {
                signaled =
                    wait_for_fences(device, 1, &entry.fence, 1u, timeout_ns) == VK_SUCCESS;
            }
            if (!signaled && !destroy_unsignaled) {
                std::lock_guard<std::mutex> lock(retired_sync_mutex);
                retired_sync.push_back(entry);
                continue;
            }
            if (entry.fence != nullptr && destroy_fence != nullptr) {
                destroy_fence(device, entry.fence, nullptr);
            }
            if (entry.acquired != nullptr && destroy_semaphore != nullptr) {
                destroy_semaphore(device, entry.acquired, nullptr);
            }
            if (entry.rendered != nullptr && destroy_semaphore != nullptr) {
                destroy_semaphore(device, entry.rendered, nullptr);
            }
        }
    }
    // Issue #1006: HDR metadata and present wait/timing entry points.
    PFN_vkSetHdrMetadataEXT set_hdr_metadata = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_surface_capabilities2 = nullptr;
    PFN_vkWaitForPresentKHR wait_for_present = nullptr;
    PFN_vkSetSwapchainPresentTimingQueueSizeEXT set_present_timing_queue_size = nullptr;
    PFN_vkGetSwapchainTimingPropertiesEXT get_swapchain_timing_properties = nullptr;
    PFN_vkGetSwapchainTimeDomainPropertiesEXT get_swapchain_time_domain_properties = nullptr;
    PFN_vkGetPastPresentationTimingEXT get_past_presentation_timing = nullptr;
    VulkanPresentTelemetry present_telemetry{};

    void RecordMemoryBarrier(VkCommandBuffer cmd, uint32_t src_stage, uint32_t src_access,
                             uint32_t dst_stage, uint32_t dst_access) {
        if (cmd_pipeline_barrier2) {
            const gpu::vk::SyncBarrierPlan plan =
                gpu::vk::PlanSyncBarrier(src_stage, src_access, dst_stage, dst_access);
            VkMemoryBarrier2 barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
            barrier.srcStageMask = plan.src_stage;
            barrier.srcAccessMask = plan.src_access;
            barrier.dstStageMask = plan.dst_stage;
            barrier.dstAccessMask = plan.dst_access;
            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.memoryBarrierCount = 1;
            dependency.pMemoryBarriers = &barrier;
            cmd_pipeline_barrier2(cmd, &dependency);
        } else if (cmd_pipeline_barrier) {
            VkMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            barrier.srcAccessMask = src_access;
            barrier.dstAccessMask = dst_access;
            cmd_pipeline_barrier(cmd, src_stage, dst_stage, 0u, 1u, &barrier, 0u, nullptr, 0u,
                                 nullptr);
        }
    }

    void RecordBufferBarrier(VkCommandBuffer cmd, VkBuffer buffer, uint32_t src_stage,
                             uint32_t src_access, uint32_t dst_stage, uint32_t dst_access) {
        if (cmd_pipeline_barrier2) {
            const gpu::vk::SyncBarrierPlan plan =
                gpu::vk::PlanSyncBarrier(src_stage, src_access, dst_stage, dst_access);
            VkBufferMemoryBarrier2 barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            barrier.srcStageMask = plan.src_stage;
            barrier.srcAccessMask = plan.src_access;
            barrier.dstStageMask = plan.dst_stage;
            barrier.dstAccessMask = plan.dst_access;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = buffer;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.bufferMemoryBarrierCount = 1;
            dependency.pBufferMemoryBarriers = &barrier;
            cmd_pipeline_barrier2(cmd, &dependency);
        } else if (cmd_pipeline_barrier) {
            VkBufferMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            barrier.srcAccessMask = src_access;
            barrier.dstAccessMask = dst_access;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = buffer;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            cmd_pipeline_barrier(cmd, src_stage, dst_stage, 0u, 0u, nullptr, 1u, &barrier, 0u,
                                 nullptr);
        }
    }

    void RecordImageBarrier(VkCommandBuffer cmd, VkImage image, uint32_t aspect_mask,
                            uint32_t old_layout, uint32_t new_layout, uint32_t src_stage,
                            uint32_t src_access, uint32_t dst_stage, uint32_t dst_access) {
        if (cmd_pipeline_barrier2) {
            const gpu::vk::SyncBarrierPlan plan =
                gpu::vk::PlanSyncBarrier(src_stage, src_access, dst_stage, dst_access);
            VkImageMemoryBarrier2 barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            barrier.srcStageMask = plan.src_stage;
            barrier.srcAccessMask = plan.src_access;
            barrier.dstStageMask = plan.dst_stage;
            barrier.dstAccessMask = plan.dst_access;
            barrier.oldLayout = old_layout;
            barrier.newLayout = new_layout;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange.aspectMask = aspect_mask;
            barrier.subresourceRange.baseMipLevel = 0;
            barrier.subresourceRange.levelCount = 1;
            barrier.subresourceRange.baseArrayLayer = 0;
            barrier.subresourceRange.layerCount = 1;
            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            cmd_pipeline_barrier2(cmd, &dependency);
        } else if (cmd_pipeline_barrier) {
            VkImageMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.srcAccessMask = src_access;
            barrier.dstAccessMask = dst_access;
            barrier.oldLayout = old_layout;
            barrier.newLayout = new_layout;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange.aspectMask = aspect_mask;
            barrier.subresourceRange.baseMipLevel = 0;
            barrier.subresourceRange.levelCount = 1;
            barrier.subresourceRange.baseArrayLayer = 0;
            barrier.subresourceRange.layerCount = 1;
            cmd_pipeline_barrier(cmd, src_stage, dst_stage, 0u, 0u, nullptr, 0u, nullptr, 1u,
                                 &barrier);
        }
    }

    VkResult SubmitCommandBuffer(VkCommandBuffer cmd, VkFence fence) {
        if (queue_submit2) {
            VkCommandBufferSubmitInfo command{};
            command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
            command.commandBuffer = cmd;
            VkSubmitInfo2 submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            submit.commandBufferInfoCount = 1;
            submit.pCommandBufferInfos = &command;
            return queue_submit2(queue, 1, &submit, fence);
        }
        if (!queue_submit) {
            return -13;
        }
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        return queue_submit(queue, 1, &submit, fence);
    }

    VkResult SubmitSwapchain(VkCommandBuffer cmd, VkSemaphore wait_semaphore,
                             VkSemaphore signal_semaphore, VkFence fence) {
        if (queue_submit2) {
            VkSemaphoreSubmitInfo wait_info{};
            wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait_info.semaphore = wait_semaphore;
            wait_info.value = 0;
            wait_info.stageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSemaphoreSubmitInfo signal_info{};
            signal_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            signal_info.semaphore = signal_semaphore;
            signal_info.value = 0;
            signal_info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkCommandBufferSubmitInfo command{};
            command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
            command.commandBuffer = cmd;
            VkSubmitInfo2 submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            submit.waitSemaphoreInfoCount = 1;
            submit.pWaitSemaphoreInfos = &wait_info;
            submit.commandBufferInfoCount = 1;
            submit.pCommandBufferInfos = &command;
            submit.signalSemaphoreInfoCount = 1;
            submit.pSignalSemaphoreInfos = &signal_info;
            return queue_submit2(queue, 1, &submit, fence);
        }
        if (!queue_submit) {
            return -13;
        }
        const VkFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &wait_semaphore;
        submit.pWaitDstStageMask = &wait_stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &signal_semaphore;
        return queue_submit(queue, 1, &submit, fence);
    }
};


namespace {

// The memory type of a resource: the required properties first, the
// preferred ones after.
int32_t FindMemoryType(VkPhysicalDevice physical_device,
                       PFN_vkGetPhysicalDeviceMemoryProperties get_props, uint32_t type_bits,
                       VkFlags required, VkFlags preferred) {
    if (!get_props) {
        return -1;
    }
    VkPhysicalDeviceMemoryProperties props{};
    get_props(physical_device, &props);
    int32_t fallback = -1;
    for (uint32_t i = 0; i < props.memoryTypeCount && i < 32u; ++i) {
        if ((type_bits & (1u << i)) == 0) {
            continue;
        }
        const VkFlags flags = props.memoryTypes[i].propertyFlags;
        if ((flags & required) != required) {
            continue;
        }
        if ((flags & preferred) == preferred) {
            return static_cast<int32_t>(i);
        }
        if (fallback < 0) {
            fallback = static_cast<int32_t>(i);
        }
    }
    return fallback;
}

// Issue #1006: an on/off runner switch. Issue #1061: only the exact value "1"
// arms it, so "false", "off", "no" and other non-"1" values stay disabled.
bool EnvSwitchEnabled(const char* name) {
    const char* value = name != nullptr ? std::getenv(name) : nullptr;
    return gpu::vk::EnvSwitchExactOneValue(value);
}

// A monotonic nanosecond clock for the present wait telemetry.
uint64_t SteadyNowNs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

}  // namespace

VulkanBackend::VulkanBackend() : impl_(std::make_unique<Impl>()) {}
VulkanBackend::~VulkanBackend() { Shutdown(); }

Status VulkanBackend::Initialize() {
    Shutdown();

#if defined(_WIN32)
    impl_->loader = LoadLibraryW(L"vulkan-1.dll");
    if (!impl_->loader) {
        return Status::Error(StatusCode::DeviceError, "vulkan-1.dll not found");
    }
    impl_->get_instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        reinterpret_cast<void*>(GetProcAddress(impl_->loader, "vkGetInstanceProcAddr")));
    impl_->vkd3d = LoadLibraryW(L"libvkd3d-1.dll");
    adapter_info_.vkd3d_proton_available = (impl_->vkd3d != nullptr);
#else
    impl_->loader = dlopen("libvulkan.so.1", RTLD_LAZY);
    if (!impl_->loader) {
        impl_->loader = dlopen("libvulkan.so", RTLD_LAZY);
    }
    if (!impl_->loader) {
        return Status::Error(StatusCode::DeviceError, "libvulkan.so.1 not found");
    }
    impl_->get_instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(impl_->loader, "vkGetInstanceProcAddr"));
    impl_->vkd3d = dlopen("libvkd3d.so.1", RTLD_LAZY);
    adapter_info_.vkd3d_proton_available = (impl_->vkd3d != nullptr);
#endif

    if (!impl_->get_instance_proc) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "vkGetInstanceProcAddr missing");
    }

    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(
        impl_->get_instance_proc(nullptr, "vkCreateInstance"));
    if (!create_instance) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "vkCreateInstance missing");
    }

    uint32_t loader_version = (1u << 22) | (1u << 12);
    auto enum_instance_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        impl_->get_instance_proc(nullptr, "vkEnumerateInstanceVersion"));
    if (enum_instance_version) {
        uint32_t reported = 0;
        if (enum_instance_version(&reported) == VK_SUCCESS && reported != 0) {
            loader_version = reported;
        }
    }
    // The newest core version the loader knows, up to 1.3: dynamic rendering
    // and the sync2 features the render passes use are core from there, and an
    // extension is only a fallback on an older loader.
    uint32_t requested_version =
        loader_version >= ((1u << 22) | (3u << 12)) ? ((1u << 22) | (3u << 12)) : loader_version;

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Blackwall";
    app_info.applicationVersion = 1;
    app_info.pEngineName = "Blackwall";
    app_info.engineVersion = 1;
    app_info.apiVersion = requested_version;

    using PFN_vkEnumerateInstanceExtensionProperties =
        VkResult(VKAPI_PTR*)(const char*, uint32_t*, VkExtensionProperties*);
    auto enum_inst_exts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        impl_->get_instance_proc(nullptr, "vkEnumerateInstanceExtensionProperties"));
    std::vector<const char*> enabled_inst_exts;
    bool has_surface_ext = false;
#if defined(_WIN32)
    bool has_platform_surface_ext = false;
#else
    bool has_xlib_surface_ext = false;
    bool has_wayland_surface_ext = false;
#endif
    bool has_properties2_ext = false;
    // Issue #1006: the instance extensions HDR10 colorspaces and extensible
    // surface capabilities need.
    bool has_swapchain_colorspace_ext = false;
    bool has_surface_capabilities2_ext = false;
    if (enum_inst_exts) {
        uint32_t inst_ext_count = 0;
        if (enum_inst_exts(nullptr, &inst_ext_count, nullptr) == VK_SUCCESS && inst_ext_count > 0) {
            std::vector<VkExtensionProperties> inst_exts(inst_ext_count);
            enum_inst_exts(nullptr, &inst_ext_count, inst_exts.data());
            for (const auto& ext : inst_exts) {
                if (std::strcmp(ext.extensionName, "VK_KHR_surface") == 0) {
                    has_surface_ext = true;
                }
                if (std::strcmp(ext.extensionName, "VK_KHR_get_physical_device_properties2") == 0) {
                    has_properties2_ext = true;
                }
                if (std::strcmp(ext.extensionName, "VK_EXT_swapchain_colorspace") == 0) {
                    has_swapchain_colorspace_ext = true;
                }
                if (std::strcmp(ext.extensionName, "VK_KHR_get_surface_capabilities2") == 0) {
                    has_surface_capabilities2_ext = true;
                }
#if defined(_WIN32)
                if (std::strcmp(ext.extensionName, "VK_KHR_win32_surface") == 0) {
                    has_platform_surface_ext = true;
                }
#else
                if (std::strcmp(ext.extensionName, "VK_KHR_xlib_surface") == 0) {
                    has_xlib_surface_ext = true;
                }
                if (std::strcmp(ext.extensionName, "VK_KHR_wayland_surface") == 0) {
                    has_wayland_surface_ext = true;
                }
#endif
            }
        }
    }
    if (has_surface_ext) {
        enabled_inst_exts.push_back("VK_KHR_surface");
#if defined(_WIN32)
        if (has_platform_surface_ext) {
            enabled_inst_exts.push_back("VK_KHR_win32_surface");
        }
#else
        if (has_xlib_surface_ext) {
            enabled_inst_exts.push_back("VK_KHR_xlib_surface");
        }
        if (has_wayland_surface_ext) {
            enabled_inst_exts.push_back("VK_KHR_wayland_surface");
        }
#endif
        if (has_swapchain_colorspace_ext) {
            enabled_inst_exts.push_back("VK_EXT_swapchain_colorspace");
        }
        if (has_surface_capabilities2_ext) {
            enabled_inst_exts.push_back("VK_KHR_get_surface_capabilities2");
        }
    }
    // Issue #1004: the descriptor-buffer extension needs the properties2 query
    // when the granted instance API is older than 1.1.
    if (has_properties2_ext &&
        requested_version < ((1u << 22) | (1u << 12))) {
        enabled_inst_exts.push_back("VK_KHR_get_physical_device_properties2");
    }

    VkInstanceCreateInfo inst_info{};
    inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_info.pApplicationInfo = &app_info;
    inst_info.enabledExtensionCount = static_cast<uint32_t>(enabled_inst_exts.size());
    inst_info.ppEnabledExtensionNames =
        enabled_inst_exts.empty() ? nullptr : enabled_inst_exts.data();

    VkResult vr = create_instance(&inst_info, nullptr, &impl_->instance);
    if (vr != VK_SUCCESS || !impl_->instance) {
        // Retry with Vulkan 1.0 if loader/ICD is 1.0 only.
        requested_version = (1u << 22);
        app_info.apiVersion = requested_version;
        vr = create_instance(&inst_info, nullptr, &impl_->instance);
        if (vr != VK_SUCCESS || !impl_->instance) {
            Shutdown();
            return Status::Error(StatusCode::DeviceError, "vkCreateInstance failed");
        }
    }

    auto load = [&](const char* name) {
        return impl_->get_instance_proc(impl_->instance, name);
    };
    impl_->destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(load("vkDestroyInstance"));
    auto enum_phys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(load("vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(load("vkGetPhysicalDeviceProperties"));
    auto get_props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        load("vkGetPhysicalDeviceProperties2"));
    if (!get_props2) {
        get_props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            load("vkGetPhysicalDeviceProperties2KHR"));
    }
    using PFN_vkGetPhysicalDeviceFeatures2 =
        void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceFeatures2*);
    auto get_features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        load("vkGetPhysicalDeviceFeatures2"));
    if (!get_features2) {
        get_features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            load("vkGetPhysicalDeviceFeatures2KHR"));
    }
    auto get_features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
        load("vkGetPhysicalDeviceFeatures"));
    auto get_qfam = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        load("vkGetPhysicalDeviceQueueFamilyProperties"));
    auto enum_exts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        load("vkEnumerateDeviceExtensionProperties"));
    auto create_dev = reinterpret_cast<PFN_vkCreateDevice>(load("vkCreateDevice"));
    impl_->destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(load("vkDestroyDevice"));
    auto get_queue = reinterpret_cast<PFN_vkGetDeviceQueue>(load("vkGetDeviceQueue"));
    impl_->create_cmd_pool = reinterpret_cast<PFN_vkCreateCommandPool>(load("vkCreateCommandPool"));
    impl_->destroy_cmd_pool = reinterpret_cast<PFN_vkDestroyCommandPool>(load("vkDestroyCommandPool"));
    impl_->alloc_cmd_bufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(load("vkAllocateCommandBuffers"));
    impl_->free_cmd_bufs = reinterpret_cast<PFN_vkFreeCommandBuffers>(load("vkFreeCommandBuffers"));
    impl_->begin_cmd_buf = reinterpret_cast<PFN_vkBeginCommandBuffer>(load("vkBeginCommandBuffer"));
    impl_->end_cmd_buf = reinterpret_cast<PFN_vkEndCommandBuffer>(load("vkEndCommandBuffer"));
    impl_->create_fence = reinterpret_cast<PFN_vkCreateFence>(load("vkCreateFence"));
    impl_->destroy_fence = reinterpret_cast<PFN_vkDestroyFence>(load("vkDestroyFence"));
    impl_->wait_for_fences = reinterpret_cast<PFN_vkWaitForFences>(load("vkWaitForFences"));
    impl_->queue_submit = reinterpret_cast<PFN_vkQueueSubmit>(load("vkQueueSubmit"));
    impl_->get_mem_props = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        load("vkGetPhysicalDeviceMemoryProperties"));
    impl_->create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(load("vkCreateBuffer"));
    impl_->destroy_buffer = reinterpret_cast<PFN_vkDestroyBuffer>(load("vkDestroyBuffer"));
    impl_->get_buf_mem_reqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(
        load("vkGetBufferMemoryRequirements"));
    impl_->alloc_mem = reinterpret_cast<PFN_vkAllocateMemory>(load("vkAllocateMemory"));
    impl_->free_mem = reinterpret_cast<PFN_vkFreeMemory>(load("vkFreeMemory"));
    impl_->bind_buf_mem = reinterpret_cast<PFN_vkBindBufferMemory>(load("vkBindBufferMemory"));
    impl_->map_mem = reinterpret_cast<PFN_vkMapMemory>(load("vkMapMemory"));
    impl_->unmap_mem = reinterpret_cast<PFN_vkUnmapMemory>(load("vkUnmapMemory"));
    impl_->cmd_copy_buffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(load("vkCmdCopyBuffer"));

    if (!enum_phys || !get_props || !get_qfam || !create_dev || !get_queue) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "Missing core Vulkan functions");
    }

    uint32_t phys_count = 0;
    if (enum_phys(impl_->instance, &phys_count, nullptr) != VK_SUCCESS || phys_count == 0) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "No Vulkan physical devices found");
    }
    std::vector<VkPhysicalDevice> phys_list(phys_count);
    enum_phys(impl_->instance, &phys_count, phys_list.data());

    // Prefer discrete GPU (2), then integrated (1), then any other device.
    uint32_t chosen_idx = 0;
    int best_score = -1;
    for (uint32_t i = 0; i < phys_count; ++i) {
        VkPhysicalDeviceProperties props{};
        get_props(phys_list[i], &props);
        int score = (props.deviceType == 2u) ? 3 : (props.deviceType == 1u ? 2 : 1);
        if (score > best_score) {
            best_score = score;
            chosen_idx = i;
        }
    }
    impl_->physical_device = phys_list[chosen_idx];

    VkPhysicalDeviceProperties props{};
    get_props(impl_->physical_device, &props);
    adapter_info_.description = props.deviceName;
    adapter_info_.api_version_major = (props.apiVersion >> 22) & 0x7Fu;
    adapter_info_.api_version_minor = (props.apiVersion >> 12) & 0x3FFu;
    adapter_info_.api_version_patch = props.apiVersion & 0xFFFu;
    adapter_info_.vendor_id = props.vendorID;
    adapter_info_.device_id = props.deviceID;
    adapter_info_.device_type = props.deviceType;
    adapter_info_.driver_version = props.driverVersion;

    bool has_swapchain_ext = false;
    bool has_create_renderpass2_ext = false;
    bool has_depth_stencil_resolve_ext = false;
    // Stage F60: the modern-path extensions, probed before the quirk table
    // speaks. The adapter's driver version feeds the ban lookup.
    bool has_mesh_shader_ext = false;
    bool has_graphics_pipeline_library_ext = false;
    bool has_descriptor_heap_ext = false;
    bool has_extended_dynamic_state3_ext = false;
    [[maybe_unused]] bool has_dma_buf_ext = false;
    bool has_sync2_ext = false;
    bool has_timeline_ext = false;
    bool has_descriptor_buffer_ext = false;
    bool has_push_descriptor_ext = false;
    bool has_buffer_device_address_ext = false;
    bool has_sparse_residency_ext = false;
    // Issue #1006: HDR metadata and present wait/timing extensions.
    bool has_hdr_metadata_ext = false;
    bool has_present_id_ext = false;
    bool has_present_wait_ext = false;
    bool has_present_id2_ext = false;
    bool has_calibrated_timestamps_ext = false;
    bool has_present_timing_ext = false;
    if (enum_exts) {
        uint32_t ext_count = 0;
        if (enum_exts(impl_->physical_device, nullptr, &ext_count, nullptr) == VK_SUCCESS && ext_count > 0) {
            std::vector<VkExtensionProperties> exts(ext_count);
            enum_exts(impl_->physical_device, nullptr, &ext_count, exts.data());
            for (const auto& ext : exts) {
                if (std::strcmp(ext.extensionName, "VK_KHR_ray_tracing_pipeline") == 0) {
                    adapter_info_.supports_ray_tracing_pipeline = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_acceleration_structure") == 0) {
                    adapter_info_.supports_acceleration_structure = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_ray_query") == 0) {
                    adapter_info_.supports_ray_query = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_dynamic_rendering") == 0) {
                    adapter_info_.supports_dynamic_rendering = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_swapchain") == 0) {
                    has_swapchain_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_create_renderpass2") == 0) {
                    has_create_renderpass2_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_depth_stencil_resolve") == 0) {
                    has_depth_stencil_resolve_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_mesh_shader") == 0) {
                    has_mesh_shader_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_graphics_pipeline_library") == 0) {
                    has_graphics_pipeline_library_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_descriptor_heap") == 0) {
                    has_descriptor_heap_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_extended_dynamic_state3") == 0) {
                    has_extended_dynamic_state3_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_external_memory_dma_buf") == 0) {
                    has_dma_buf_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_synchronization2") == 0) {
                    has_sync2_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_timeline_semaphore") == 0) {
                    has_timeline_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_descriptor_buffer") == 0) {
                    has_descriptor_buffer_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_push_descriptor") == 0) {
                    has_push_descriptor_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_buffer_device_address") == 0) {
                    has_buffer_device_address_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_sparse_residency") == 0) {
                    has_sparse_residency_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_hdr_metadata") == 0) {
                    has_hdr_metadata_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_present_id") == 0) {
                    has_present_id_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_present_wait") == 0) {
                    has_present_wait_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_present_id2") == 0) {
                    has_present_id2_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_KHR_calibrated_timestamps") == 0) {
                    has_calibrated_timestamps_ext = true;
                } else if (std::strcmp(ext.extensionName, "VK_EXT_present_timing") == 0) {
                    has_present_timing_ext = true;
                }
            }
        }
    }

    // Stage F60: the quirk table has the last word on the modern-path
    // extensions. An extension the device reports but a ban row covers is
    // probed and recorded, and still never enabled.
    adapter_info_.supports_mesh_shader = has_mesh_shader_ext;
    adapter_info_.supports_graphics_pipeline_library = has_graphics_pipeline_library_ext;
    adapter_info_.supports_descriptor_heap = has_descriptor_heap_ext;
    adapter_info_.supports_extended_dynamic_state3 = has_extended_dynamic_state3_ext;
    const uint32_t vendor = adapter_info_.vendor_id;
    const uint32_t driver = adapter_info_.driver_version;
    adapter_info_.mesh_shader_enabled =
        has_mesh_shader_ext && !gpu::ExtensionBanned("VK_EXT_mesh_shader", vendor, driver);
    adapter_info_.graphics_pipeline_library_enabled =
        has_graphics_pipeline_library_ext &&
        !gpu::ExtensionBanned("VK_EXT_graphics_pipeline_library", vendor, driver);
    // The descriptor-heap gate is the desc_heap module's own: one decision
    // path for the backend and the tests, over the same quirk table.
    adapter_info_.descriptor_heap_enabled =
        gpu::desc_heap::GateDescriptorHeap(has_descriptor_heap_ext, vendor, driver)
            .enabled;
    adapter_info_.extended_dynamic_state3_enabled =
        has_extended_dynamic_state3_ext &&
        !gpu::ExtensionBanned("VK_EXT_extended_dynamic_state3", vendor, driver);

    // Issue #1003: probe synchronization2 and timeline semaphores through the
    // physical device features query. The effective API version is the lower
    // of the device's own version and the instance version the loader granted,
    // so an older loader falls back to the extension paths.
    const uint32_t effective_api =
        props.apiVersion < requested_version ? props.apiVersion : requested_version;
    const bool properties2_supported =
        get_props2 != nullptr &&
        (effective_api >= ((1u << 22) | (1u << 12)) || has_properties2_ext);
    bool sync2_feature = false;
    bool timeline_feature = false;
    bool descriptor_buffer_feature = false;
    bool buffer_device_address_feature = false;
    VkPhysicalDeviceFeatures core_features{};
    // Issue #1006: the present wait/timing feature bits.
    bool present_id_feature = false;
    bool present_wait_feature = false;
    bool present_id2_feature = false;
    bool present_timing_feature = false;
    bool present_at_absolute_time_feature = false;
    bool present_at_relative_time_feature = false;
    if (get_features2) {
        VkPhysicalDeviceSynchronization2Features sync2_query{};
        sync2_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
        VkPhysicalDeviceTimelineSemaphoreFeatures timeline_query{};
        timeline_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
        VkPhysicalDeviceBufferDeviceAddressFeatures bda_query{};
        bda_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
        VkPhysicalDeviceDescriptorBufferFeaturesEXT db_query{};
        db_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
        VkPhysicalDevicePresentIdFeaturesKHR present_id_query{};
        present_id_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
        VkPhysicalDevicePresentWaitFeaturesKHR present_wait_query{};
        present_wait_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
        VkPhysicalDevicePresentId2FeaturesKHR present_id2_query{};
        present_id2_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
        VkPhysicalDevicePresentTimingFeaturesEXT present_timing_query{};
        present_timing_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
        void* query_chain = &timeline_query;
        timeline_query.pNext = nullptr;
        if (has_present_id_ext) {
            present_id_query.pNext = query_chain;
            query_chain = &present_id_query;
        }
        if (has_present_wait_ext) {
            present_wait_query.pNext = query_chain;
            query_chain = &present_wait_query;
        }
        if (has_present_id2_ext) {
            present_id2_query.pNext = query_chain;
            query_chain = &present_id2_query;
        }
        if (has_present_timing_ext) {
            present_timing_query.pNext = query_chain;
            query_chain = &present_timing_query;
        }
        const bool chain_bda = effective_api >= ((1u << 22) | (1u << 12)) ||
                               has_buffer_device_address_ext ||
                               has_descriptor_buffer_ext;
        if (chain_bda) {
            bda_query.pNext = query_chain;
            query_chain = &bda_query;
            if (has_descriptor_buffer_ext) {
                db_query.pNext = query_chain;
                query_chain = &db_query;
            }
        } else if (has_descriptor_buffer_ext) {
            db_query.pNext = query_chain;
            query_chain = &db_query;
        }
        VkPhysicalDeviceFeatures2 features2{};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = &sync2_query;
        sync2_query.pNext = query_chain;
        get_features2(impl_->physical_device, &features2);
        sync2_feature = sync2_query.synchronization2 != 0;
        timeline_feature = timeline_query.timelineSemaphore != 0;
        if (has_present_id_ext) {
            present_id_feature = present_id_query.presentId != 0;
        }
        if (has_present_wait_ext) {
            present_wait_feature = present_wait_query.presentWait != 0;
        }
        if (has_present_id2_ext) {
            present_id2_feature = present_id2_query.presentId2 != 0;
        }
        if (has_present_timing_ext) {
            present_timing_feature = present_timing_query.presentTiming != 0;
            present_at_absolute_time_feature =
                present_timing_query.presentAtAbsoluteTime != 0;
            present_at_relative_time_feature =
                present_timing_query.presentAtRelativeTime != 0;
        }
        buffer_device_address_feature = bda_query.bufferDeviceAddress != 0;
        descriptor_buffer_feature = db_query.descriptorBuffer != 0;
        core_features = features2.features;
    } else if (get_features) {
        get_features(impl_->physical_device, &core_features);
    }
    gpu::vk::SyncFeatureCaps sync_caps;
    sync_caps.api_version_major = (effective_api >> 22) & 0x7Fu;
    sync_caps.api_version_minor = (effective_api >> 12) & 0x3FFu;
    sync_caps.synchronization2_extension = has_sync2_ext;
    sync_caps.timeline_semaphore_extension = has_timeline_ext;
    sync_caps.synchronization2_feature = sync2_feature;
    sync_caps.timeline_semaphore_feature = timeline_feature;
    const gpu::vk::SyncFeaturePlan sync_plan = gpu::vk::PlanSyncFeatures(sync_caps);
    adapter_info_.supports_synchronization2 = sync_plan.supports_synchronization2;
    adapter_info_.supports_timeline_semaphore = sync_plan.supports_timeline_semaphore;
    adapter_info_.synchronization2_enabled = sync_plan.enable_synchronization2;
    adapter_info_.timeline_semaphore_enabled = sync_plan.enable_timeline_semaphore;

    // Issue #1004: query the descriptor-buffer and push-descriptor properties
    // through vkGetPhysicalDeviceProperties2 and decide the binding path from
    // the effective API, the extension list, the feature bits, the quirk table
    // and the environment switch.
    gpu::vk::DescriptorBufferProperties descriptor_buffer_props;
    if (properties2_supported &&
        (has_descriptor_buffer_ext || has_push_descriptor_ext)) {
        VkPhysicalDeviceDescriptorBufferPropertiesEXT db_props_query{};
        db_props_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT;
        VkPhysicalDevicePushDescriptorPropertiesKHR push_props_query{};
        push_props_query.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR;
        void* props_chain = nullptr;
        if (has_push_descriptor_ext) {
            push_props_query.pNext = props_chain;
            props_chain = &push_props_query;
        }
        if (has_descriptor_buffer_ext) {
            db_props_query.pNext = props_chain;
            props_chain = &db_props_query;
        }
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = props_chain;
        get_props2(impl_->physical_device, &props2);
        descriptor_buffer_props.offset_alignment =
            db_props_query.descriptorBufferOffsetAlignment;
        descriptor_buffer_props.combined_image_sampler_single_array =
            db_props_query.combinedImageSamplerDescriptorSingleArray != 0;
        descriptor_buffer_props.bufferless_push_descriptors =
            db_props_query.bufferlessPushDescriptors != 0;
        descriptor_buffer_props.max_descriptor_buffer_bindings =
            db_props_query.maxDescriptorBufferBindings;
        descriptor_buffer_props.sampler_size = db_props_query.samplerDescriptorSize;
        descriptor_buffer_props.combined_image_sampler_size =
            db_props_query.combinedImageSamplerDescriptorSize;
        descriptor_buffer_props.sampled_image_size =
            db_props_query.sampledImageDescriptorSize;
        descriptor_buffer_props.storage_image_size =
            db_props_query.storageImageDescriptorSize;
        descriptor_buffer_props.uniform_texel_buffer_size =
            db_props_query.uniformTexelBufferDescriptorSize;
        descriptor_buffer_props.storage_texel_buffer_size =
            db_props_query.storageTexelBufferDescriptorSize;
        descriptor_buffer_props.uniform_buffer_size =
            db_props_query.uniformBufferDescriptorSize;
        descriptor_buffer_props.storage_buffer_size =
            db_props_query.storageBufferDescriptorSize;
        descriptor_buffer_props.input_attachment_size =
            db_props_query.inputAttachmentDescriptorSize;
        descriptor_buffer_props.acceleration_structure_size =
            db_props_query.accelerationStructureDescriptorSize;
        descriptor_buffer_props.max_sampler_range =
            db_props_query.maxSamplerDescriptorBufferRange;
        descriptor_buffer_props.max_resource_range =
            db_props_query.maxResourceDescriptorBufferRange;
        descriptor_buffer_props.address_space_size =
            db_props_query.descriptorBufferAddressSpaceSize;
        descriptor_buffer_props.max_push_descriptors =
            has_push_descriptor_ext ? push_props_query.maxPushDescriptors : 0u;
    }
    const bool descriptor_buffer_props_ok =
        descriptor_buffer_props.address_space_size > 0u &&
        descriptor_buffer_props.storage_buffer_size > 0u;
    gpu::vk::DescriptorBufferCaps descriptor_buffer_caps;
    descriptor_buffer_caps.descriptor_buffer_extension = has_descriptor_buffer_ext;
    descriptor_buffer_caps.descriptor_buffer_feature =
        descriptor_buffer_feature && descriptor_buffer_props_ok;
    descriptor_buffer_caps.push_descriptor_extension = has_push_descriptor_ext;
    descriptor_buffer_caps.buffer_device_address = buffer_device_address_feature;
    descriptor_buffer_caps.properties2_supported = properties2_supported;
    descriptor_buffer_caps.descriptor_buffer_banned =
        gpu::ExtensionBanned("VK_EXT_descriptor_buffer", vendor, driver);
    descriptor_buffer_caps.push_descriptor_banned =
        gpu::ExtensionBanned("VK_KHR_push_descriptor", vendor, driver);
    descriptor_buffer_caps.switch_armed = gpu::vk::DescriptorBufferSwitchArmed(
        std::getenv("BLACKWALL_VULKAN_DESCRIPTOR_BUFFERS"));
    const gpu::vk::DescriptorBufferPlan descriptor_buffer_plan =
        gpu::vk::PlanDescriptorBufferBinding(descriptor_buffer_caps);
    adapter_info_.supports_descriptor_buffer =
        descriptor_buffer_plan.supports_descriptor_buffer;
    adapter_info_.descriptor_buffer_enabled =
        descriptor_buffer_plan.enable_descriptor_buffer;
    adapter_info_.supports_push_descriptor =
        descriptor_buffer_plan.supports_push_descriptors;
    adapter_info_.push_descriptor_enabled =
        descriptor_buffer_plan.enable_push_descriptors;
    impl_->descriptor_buffer_props = descriptor_buffer_props;
    // Issue #1005: sparse binding/residency capabilities. The core 1.0 feature
    // bits drive the sparse virtual arena; VK_KHR_sparse_residency, when the
    // device advertises it, is accepted beside the core residency feature.
    const bool sparse_binding_feature = core_features.features[44] != 0;
    const bool sparse_residency_feature = core_features.features[45] != 0;
    adapter_info_.supports_sparse_binding = sparse_binding_feature;
    adapter_info_.supports_sparse_residency =
        sparse_residency_feature || has_sparse_residency_ext;
    adapter_info_.sparse_binding_enabled = false;
    // Issue #1006: HDR10 swapchain support and present wait/timing, decided by
    // the device-free planners from the instance and device probes. The
    // present timing path is behind the off-by-default switch, so the default
    // sRGB/FIFO path and its present behaviour are unchanged.
    adapter_info_.supports_swapchain_colorspace =
        has_surface_ext && has_swapchain_colorspace_ext;
    adapter_info_.supports_hdr_metadata = has_hdr_metadata_ext;
    adapter_info_.hdr_metadata_enabled = has_hdr_metadata_ext;
    gpu::vk::PresentTimingCaps present_caps;
    present_caps.timing_switch_enabled = EnvSwitchEnabled("BLACKWALL_VULKAN_PRESENT_TIMING");
    present_caps.present_id_extension = has_present_id_ext;
    present_caps.present_id_feature = present_id_feature;
    present_caps.present_wait_extension = has_present_wait_ext;
    present_caps.present_wait_feature = present_wait_feature;
    present_caps.present_id2_extension = has_present_id2_ext;
    present_caps.present_id2_feature = present_id2_feature;
    present_caps.surface_capabilities2_extension =
        has_surface_ext && has_surface_capabilities2_ext;
    present_caps.calibrated_timestamps_extension = has_calibrated_timestamps_ext;
    present_caps.present_timing_extension = has_present_timing_ext;
    present_caps.present_timing_feature = present_timing_feature;
    present_caps.present_at_absolute_time_feature = present_at_absolute_time_feature;
    present_caps.present_at_relative_time_feature = present_at_relative_time_feature;
    const gpu::vk::PresentTimingPlan present_plan =
        gpu::vk::PlanPresentTiming(present_caps);
    adapter_info_.supports_present_wait = present_plan.supports_present_wait;
    adapter_info_.present_wait_enabled = present_plan.enable_present_wait;
    adapter_info_.supports_present_timing = present_plan.supports_present_timing;
    adapter_info_.present_timing_enabled = present_plan.enable_present_timing;
    adapter_info_.present_timing_absolute = present_plan.absolute_time_pacing;
    adapter_info_.present_timing_relative = present_plan.relative_time_pacing;

    // Presentation requires both instance surface extensions and device swapchain extension.
#if defined(_WIN32)
    presentation_supported_ = has_surface_ext && has_platform_surface_ext && has_swapchain_ext;
#else
    presentation_supported_ = has_surface_ext && (has_xlib_surface_ext || has_wayland_surface_ext) && has_swapchain_ext;
#endif
    if (presentation_supported_) {
#if defined(_WIN32)
        impl_->create_surface = reinterpret_cast<PFN_vkCreateSurfaceKHR>(
            load("vkCreateWin32SurfaceKHR"));
#else
        impl_->create_xlib_surface = reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(
            load("vkCreateXlibSurfaceKHR"));
        impl_->create_wayland_surface = reinterpret_cast<PFN_vkCreateWaylandSurfaceKHR>(
            load("vkCreateWaylandSurfaceKHR"));
#endif
        impl_->destroy_surface = reinterpret_cast<PFN_vkDestroySurfaceKHR>(
            load("vkDestroySurfaceKHR"));
        impl_->get_present_modes = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
            load("vkGetPhysicalDeviceSurfacePresentModesKHR"));
        impl_->get_surface_support = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
            load("vkGetPhysicalDeviceSurfaceSupportKHR"));
        impl_->get_surface_capabilities = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
            load("vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
        impl_->get_surface_formats = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(
            load("vkGetPhysicalDeviceSurfaceFormatsKHR"));
        if (has_surface_capabilities2_ext) {
            impl_->get_surface_capabilities2 =
                reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
                    load("vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
        }
    }

    uint32_t qf_count = 0;
    get_qfam(impl_->physical_device, &qf_count, nullptr);
    if (qf_count == 0) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "No Vulkan queue families");
    }
    std::vector<VkQueueFamilyProperties> qfams(qf_count);
    get_qfam(impl_->physical_device, &qf_count, qfams.data());
    uint32_t chosen_qf = 0;
    bool found_qf = false;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if ((qfams[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            chosen_qf = i;
            found_qf = true;
            break;
        }
    }
    if (!found_qf) {
        for (uint32_t i = 0; i < qf_count; ++i) {
            if (qfams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                chosen_qf = i;
                found_qf = true;
                break;
            }
        }
    }
    if (!found_qf) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "No graphics-capable Vulkan queue family");
    }
    impl_->queue_family = chosen_qf;

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = chosen_qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    // Issue #1005: the sparse binding queue. Prefer the main queue family;
    // otherwise request one queue from the first sparse-capable family.
    uint32_t sparse_qf = chosen_qf;
    bool has_sparse_qf = false;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if ((qfams[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0) {
            sparse_qf = i;
            has_sparse_qf = true;
            break;
        }
    }
    if ((qfams[chosen_qf].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0) {
        sparse_qf = chosen_qf;
        has_sparse_qf = true;
    }
    std::vector<VkDeviceQueueCreateInfo> queue_infos;
    queue_infos.push_back(qci);
    VkDeviceQueueCreateInfo sparse_qci{};
    if (has_sparse_qf && sparse_qf != chosen_qf) {
        sparse_qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        sparse_qci.queueFamilyIndex = sparse_qf;
        sparse_qci.queueCount = 1;
        sparse_qci.pQueuePriorities = &prio;
        queue_infos.push_back(sparse_qci);
    }

    std::vector<const char*> enabled_dev_exts;
    if (has_swapchain_ext) {
        enabled_dev_exts.push_back("VK_KHR_swapchain");
    }
    // Stage F60: the modern-path extensions join the enabled set only when
    // the quirk table left them on, and each feature struct is chained in.
    if (adapter_info_.graphics_pipeline_library_enabled) {
        enabled_dev_exts.push_back("VK_EXT_graphics_pipeline_library");
    }
    if (adapter_info_.mesh_shader_enabled) {
        enabled_dev_exts.push_back("VK_EXT_mesh_shader");
    }
    if (adapter_info_.descriptor_heap_enabled) {
        enabled_dev_exts.push_back("VK_EXT_descriptor_heap");
    }
    if (sync_plan.enable_synchronization2_extension) {
        enabled_dev_exts.push_back("VK_KHR_synchronization2");
    }
    if (sync_plan.enable_timeline_semaphore_extension) {
        enabled_dev_exts.push_back("VK_KHR_timeline_semaphore");
    }
    // Issue #1004: the descriptor-buffer and push-descriptor extensions join
    // the enabled set only when the capability and switch gate left them on.
    if (adapter_info_.descriptor_buffer_enabled) {
        enabled_dev_exts.push_back("VK_EXT_descriptor_buffer");
        if (effective_api < ((1u << 22) | (2u << 12)) && has_buffer_device_address_ext) {
            enabled_dev_exts.push_back("VK_KHR_buffer_device_address");
        }
    }
    if (adapter_info_.push_descriptor_enabled) {
        enabled_dev_exts.push_back("VK_KHR_push_descriptor");
    }
    // Issue #1006: HDR metadata and present wait/timing extensions. The
    // present extensions stay off unless the present timing switch armed them
    // at device creation.
    if (adapter_info_.hdr_metadata_enabled) {
        enabled_dev_exts.push_back("VK_EXT_hdr_metadata");
    }
    if (adapter_info_.present_wait_enabled) {
        enabled_dev_exts.push_back("VK_KHR_present_id");
        enabled_dev_exts.push_back("VK_KHR_present_wait");
    }
    if (adapter_info_.present_timing_enabled) {
        enabled_dev_exts.push_back("VK_KHR_present_id2");
        enabled_dev_exts.push_back("VK_KHR_calibrated_timestamps");
        enabled_dev_exts.push_back("VK_EXT_present_timing");
    }
#if !defined(_WIN32)
    // Stage F60: the dma-buf import the /dev/udmabuf guest regions feed. The
    // external-memory handle types are core in 1.1; the dma-buf one is the
    // extension's.
    if (has_dma_buf_ext) {
        enabled_dev_exts.push_back("VK_EXT_external_memory_dma_buf");
    }
#endif
    // VK_EXT_extended_dynamic_state3 is probed and ban-filtered but not
    // enabled: nothing in this stage records through it, and an extension
    // nothing uses is surface area, not a feature.
    VkPhysicalDeviceDynamicRenderingFeatures dyn_rendering{};
    dyn_rendering.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    dyn_rendering.dynamicRendering = 1u;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_features{};
    gpl_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
    gpl_features.graphicsPipelineLibrary = 1u;
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh_features{};
    mesh_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT;
    mesh_features.taskShader = 1u;
    mesh_features.meshShader = 1u;
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heap_features{};
    heap_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT;
    heap_features.descriptorHeap = 1u;
    VkPhysicalDeviceSynchronization2Features sync2_features{};
    sync2_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    sync2_features.synchronization2 = 1u;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features{};
    timeline_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    timeline_features.timelineSemaphore = 1u;
    VkPhysicalDeviceBufferDeviceAddressFeatures bda_features{};
    bda_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
    bda_features.bufferDeviceAddress = 1u;
    VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer_features{};
    descriptor_buffer_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
    descriptor_buffer_features.descriptorBuffer = 1u;
    // Issue #1006: the present id/wait/timing feature structs.
    VkPhysicalDevicePresentIdFeaturesKHR present_id_features{};
    present_id_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
    present_id_features.presentId = 1u;
    VkPhysicalDevicePresentWaitFeaturesKHR present_wait_features{};
    present_wait_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
    present_wait_features.presentWait = 1u;
    VkPhysicalDevicePresentId2FeaturesKHR present_id2_features{};
    present_id2_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
    present_id2_features.presentId2 = 1u;
    VkPhysicalDevicePresentTimingFeaturesEXT present_timing_features{};
    present_timing_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
    present_timing_features.presentTiming = 1u;
    present_timing_features.presentAtAbsoluteTime =
        adapter_info_.present_timing_absolute ? 1u : 0u;
    present_timing_features.presentAtRelativeTime =
        adapter_info_.present_timing_relative ? 1u : 0u;

    // VK_KHR_dynamic_rendering is an extension of Vulkan 1.1 that builds on
    // the render pass 2 and the depth stencil resolve extensions, so they are
    // enabled with it when the instance is older than 1.2.
    if (adapter_info_.supports_dynamic_rendering) {
        if (has_create_renderpass2_ext) {
            enabled_dev_exts.push_back("VK_KHR_create_renderpass2");
        }
        if (has_depth_stencil_resolve_ext) {
            enabled_dev_exts.push_back("VK_KHR_depth_stencil_resolve");
        }
    }

    bool sparse_feature_requested = sparse_binding_feature && has_sparse_qf;
    VkPhysicalDeviceFeatures enabled_features{};
    if (sparse_feature_requested) {
        enabled_features.features[44] = 1u;
        if (sparse_residency_feature) enabled_features.features[45] = 1u;
    }
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = static_cast<uint32_t>(queue_infos.size());
    dci.pQueueCreateInfos = queue_infos.data();
    dci.pEnabledFeatures = sparse_feature_requested ? &enabled_features : nullptr;
    // The feature chain: dynamic rendering first (the present path records
    // into it), then the F60 features behind it.
    void* feature_chain = nullptr;
    if (adapter_info_.descriptor_buffer_enabled) {
        descriptor_buffer_features.pNext = feature_chain;
        feature_chain = &descriptor_buffer_features;
    }
    if (adapter_info_.descriptor_buffer_enabled) {
        bda_features.pNext = feature_chain;
        feature_chain = &bda_features;
    }
    if (adapter_info_.descriptor_heap_enabled) {
        heap_features.pNext = feature_chain;
        feature_chain = &heap_features;
    }
    if (adapter_info_.mesh_shader_enabled) {
        mesh_features.pNext = feature_chain;
        feature_chain = &mesh_features;
    }
    if (adapter_info_.graphics_pipeline_library_enabled) {
        gpl_features.pNext = feature_chain;
        feature_chain = &gpl_features;
    }
    if (adapter_info_.present_timing_enabled) {
        present_timing_features.pNext = feature_chain;
        feature_chain = &present_timing_features;
        present_id2_features.pNext = feature_chain;
        feature_chain = &present_id2_features;
    }
    if (adapter_info_.present_wait_enabled) {
        present_wait_features.pNext = feature_chain;
        feature_chain = &present_wait_features;
        present_id_features.pNext = feature_chain;
        feature_chain = &present_id_features;
    }
    if (adapter_info_.timeline_semaphore_enabled) {
        timeline_features.pNext = feature_chain;
        feature_chain = &timeline_features;
    }
    if (adapter_info_.synchronization2_enabled) {
        sync2_features.pNext = feature_chain;
        feature_chain = &sync2_features;
    }
    if (adapter_info_.supports_dynamic_rendering) {
        dyn_rendering.pNext = feature_chain;
        feature_chain = &dyn_rendering;
    }
    if (adapter_info_.supports_dynamic_rendering) {
        enabled_dev_exts.push_back("VK_KHR_dynamic_rendering");
    }
    dci.pNext = feature_chain;
    dci.enabledExtensionCount = static_cast<uint32_t>(enabled_dev_exts.size());
    dci.ppEnabledExtensionNames =
        enabled_dev_exts.empty() ? nullptr : enabled_dev_exts.data();

    vr = create_dev(impl_->physical_device, &dci, nullptr, &impl_->device);
    if ((vr != VK_SUCCESS || !impl_->device) && dci.pNext != nullptr) {
        // Graded fallback, first step: the ICD rejected the chained request,
        // but the rejection may be about the F60 feature surface rather than
        // the present path. Retry with the dynamic rendering feature alone:
        // the present path keeps recording, and every F60 feature gates off
        // through its own flag, exactly as if the extension had probed
        // absent.
        enabled_dev_exts.erase(
            std::remove_if(enabled_dev_exts.begin(), enabled_dev_exts.end(),
                           [](const char* e) {
                               return std::strcmp(e, "VK_EXT_mesh_shader") == 0 ||
                                      std::strcmp(e, "VK_EXT_graphics_pipeline_library") == 0 ||
                                      std::strcmp(e, "VK_EXT_descriptor_heap") == 0 ||
                                      std::strcmp(e, "VK_EXT_extended_dynamic_state3") == 0 ||
                                      std::strcmp(e, "VK_EXT_descriptor_buffer") == 0 ||
                                      std::strcmp(e, "VK_KHR_push_descriptor") == 0 ||
                                      std::strcmp(e, "VK_KHR_buffer_device_address") == 0;
                           }),
            enabled_dev_exts.end());
        mesh_features.pNext = nullptr;
        gpl_features.pNext = nullptr;
        heap_features.pNext = nullptr;
        timeline_features.pNext = nullptr;
        sync2_features.pNext = nullptr;
        dyn_rendering.pNext = nullptr;
        bda_features.pNext = nullptr;
        descriptor_buffer_features.pNext = nullptr;
        present_id_features.pNext = nullptr;
        present_wait_features.pNext = nullptr;
        present_id2_features.pNext = nullptr;
        present_timing_features.pNext = nullptr;
        // The first retry keeps the dynamic rendering, synchronization2,
        // timeline, descriptor buffer and present timing features when their
        // extensions were probed and stay enabled: a feature struct for an
        // extension the request does not enable is an invalid
        // VkDeviceCreateInfo, and the ICD would be right to reject it again.
        void* retry_chain = nullptr;
        if (adapter_info_.present_timing_enabled) {
            present_timing_features.pNext = retry_chain;
            retry_chain = &present_timing_features;
            present_id2_features.pNext = retry_chain;
            retry_chain = &present_id2_features;
        }
        if (adapter_info_.present_wait_enabled) {
            present_wait_features.pNext = retry_chain;
            retry_chain = &present_wait_features;
            present_id_features.pNext = retry_chain;
            retry_chain = &present_id_features;
        }
        if (adapter_info_.timeline_semaphore_enabled) {
            timeline_features.pNext = retry_chain;
            retry_chain = &timeline_features;
        }
        if (adapter_info_.synchronization2_enabled) {
            sync2_features.pNext = retry_chain;
            retry_chain = &sync2_features;
        }
        if (adapter_info_.supports_dynamic_rendering) {
            dyn_rendering.pNext = retry_chain;
            retry_chain = &dyn_rendering;
        }
        dci.pNext = retry_chain;
        adapter_info_.mesh_shader_enabled = false;
        adapter_info_.graphics_pipeline_library_enabled = false;
        adapter_info_.descriptor_heap_enabled = false;
        adapter_info_.extended_dynamic_state3_enabled = false;
        adapter_info_.descriptor_buffer_enabled = false;
        adapter_info_.push_descriptor_enabled = false;
        dci.enabledExtensionCount = static_cast<uint32_t>(enabled_dev_exts.size());
        dci.ppEnabledExtensionNames =
            enabled_dev_exts.empty() ? nullptr : enabled_dev_exts.data();
        vr = create_dev(impl_->physical_device, &dci, nullptr, &impl_->device);
    }
    if ((vr != VK_SUCCESS || !impl_->device) &&
        (adapter_info_.synchronization2_enabled ||
         adapter_info_.timeline_semaphore_enabled ||
         adapter_info_.present_wait_enabled ||
         adapter_info_.present_timing_enabled)) {
        // Graded fallback, second step: synchronization2, timeline semaphores
        // and the present wait/timing features are dropped together, keeping
        // dynamic rendering when it is supported, so an ICD that refuses any
        // of them still gets the present path and the legacy barrier, semaphore
        // and FIFO fallback.
        enabled_dev_exts.erase(
            std::remove_if(enabled_dev_exts.begin(), enabled_dev_exts.end(),
                           [](const char* e) {
                               return std::strcmp(e, "VK_KHR_synchronization2") == 0 ||
                                      std::strcmp(e, "VK_KHR_timeline_semaphore") == 0 ||
                                      std::strcmp(e, "VK_KHR_present_id") == 0 ||
                                      std::strcmp(e, "VK_KHR_present_wait") == 0 ||
                                      std::strcmp(e, "VK_KHR_present_id2") == 0 ||
                                      std::strcmp(e, "VK_KHR_calibrated_timestamps") == 0 ||
                                      std::strcmp(e, "VK_EXT_present_timing") == 0;
                           }),
            enabled_dev_exts.end());
        timeline_features.pNext = nullptr;
        sync2_features.pNext = nullptr;
        dyn_rendering.pNext = nullptr;
        present_id_features.pNext = nullptr;
        present_wait_features.pNext = nullptr;
        present_id2_features.pNext = nullptr;
        present_timing_features.pNext = nullptr;
        dci.pNext = adapter_info_.supports_dynamic_rendering
                        ? static_cast<void*>(&dyn_rendering)
                        : nullptr;
        adapter_info_.synchronization2_enabled = false;
        adapter_info_.timeline_semaphore_enabled = false;
        adapter_info_.present_wait_enabled = false;
        adapter_info_.present_timing_enabled = false;
        adapter_info_.present_timing_absolute = false;
        adapter_info_.present_timing_relative = false;
        dci.enabledExtensionCount = static_cast<uint32_t>(enabled_dev_exts.size());
        dci.ppEnabledExtensionNames =
            enabled_dev_exts.empty() ? nullptr : enabled_dev_exts.data();
        vr = create_dev(impl_->physical_device, &dci, nullptr, &impl_->device);
    }
    if ((vr != VK_SUCCESS || !impl_->device) && dci.pNext != nullptr) {
        // Graded fallback, third step: the ICD rejects even the dynamic
        // rendering feature, so the device is made without the feature chain
        // at all: no dynamic rendering and no modern feature either, because
        // none of them was enabled by the device that was made. The present
        // path answers its own "no dynamic rendering" status through the
        // flags this clears.
        dci.pNext = nullptr;
        dci.pEnabledFeatures = nullptr;
        sparse_feature_requested = false;
        enabled_dev_exts.clear();
        if (has_swapchain_ext) {
            enabled_dev_exts.push_back("VK_KHR_swapchain");
        }
        dci.enabledExtensionCount = static_cast<uint32_t>(enabled_dev_exts.size());
        dci.ppEnabledExtensionNames =
            enabled_dev_exts.empty() ? nullptr : enabled_dev_exts.data();
        adapter_info_.supports_dynamic_rendering = false;
        adapter_info_.mesh_shader_enabled = false;
        adapter_info_.graphics_pipeline_library_enabled = false;
        adapter_info_.descriptor_heap_enabled = false;
        adapter_info_.extended_dynamic_state3_enabled = false;
        adapter_info_.synchronization2_enabled = false;
        adapter_info_.timeline_semaphore_enabled = false;
        adapter_info_.descriptor_buffer_enabled = false;
        adapter_info_.push_descriptor_enabled = false;
        adapter_info_.hdr_metadata_enabled = false;
        adapter_info_.present_wait_enabled = false;
        adapter_info_.present_timing_enabled = false;
        adapter_info_.present_timing_absolute = false;
        adapter_info_.present_timing_relative = false;
        vr = create_dev(impl_->physical_device, &dci, nullptr, &impl_->device);
    }
    if (vr != VK_SUCCESS || !impl_->device) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "vkCreateDevice failed");
    }
    get_queue(impl_->device, chosen_qf, 0, &impl_->queue);
    if (sparse_feature_requested && has_sparse_qf) {
        if (sparse_qf == chosen_qf) {
            impl_->sparse_queue = impl_->queue;
        } else {
            get_queue(impl_->device, sparse_qf, 0, &impl_->sparse_queue);
        }
        impl_->sparse_queue_family = sparse_qf;
    }

    // The device level functions (the command, the resource and the
    // descriptor ones) come from the device.
    impl_->get_device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        impl_->get_instance_proc(impl_->instance, "vkGetDeviceProcAddr"));
    if (impl_->get_device_proc) {
        auto load_device = [&](const char* name) {
            return impl_->get_device_proc(impl_->device, name);
        };
        impl_->create_image =
            reinterpret_cast<PFN_vkCreateImage>(load_device("vkCreateImage"));
        impl_->destroy_image =
            reinterpret_cast<PFN_vkDestroyImage>(load_device("vkDestroyImage"));
        impl_->create_image_view =
            reinterpret_cast<PFN_vkCreateImageView>(load_device("vkCreateImageView"));
        impl_->destroy_image_view =
            reinterpret_cast<PFN_vkDestroyImageView>(load_device("vkDestroyImageView"));
        impl_->get_image_mem_reqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(
            load_device("vkGetImageMemoryRequirements"));
        impl_->bind_image_mem =
            reinterpret_cast<PFN_vkBindImageMemory>(load_device("vkBindImageMemory"));
        impl_->create_sampler =
            reinterpret_cast<PFN_vkCreateSampler>(load_device("vkCreateSampler"));
        impl_->destroy_sampler =
            reinterpret_cast<PFN_vkDestroySampler>(load_device("vkDestroySampler"));
        impl_->create_shader_module =
            reinterpret_cast<PFN_vkCreateShaderModule>(load_device("vkCreateShaderModule"));
        impl_->destroy_shader_module =
            reinterpret_cast<PFN_vkDestroyShaderModule>(load_device("vkDestroyShaderModule"));
        impl_->create_graphics_pipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(
            load_device("vkCreateGraphicsPipelines"));
        impl_->create_compute_pipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(
            load_device("vkCreateComputePipelines"));
        impl_->destroy_pipeline =
            reinterpret_cast<PFN_vkDestroyPipeline>(load_device("vkDestroyPipeline"));
        impl_->create_pipeline_layout =
            reinterpret_cast<PFN_vkCreatePipelineLayout>(load_device("vkCreatePipelineLayout"));
        impl_->destroy_pipeline_layout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(
            load_device("vkDestroyPipelineLayout"));
        impl_->create_descriptor_set_layout = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(
            load_device("vkCreateDescriptorSetLayout"));
        impl_->destroy_descriptor_set_layout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(
            load_device("vkDestroyDescriptorSetLayout"));
        impl_->create_descriptor_pool = reinterpret_cast<PFN_vkCreateDescriptorPool>(
            load_device("vkCreateDescriptorPool"));
        impl_->destroy_descriptor_pool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(
            load_device("vkDestroyDescriptorPool"));
        impl_->allocate_descriptor_sets = reinterpret_cast<PFN_vkAllocateDescriptorSets>(
            load_device("vkAllocateDescriptorSets"));
        impl_->free_descriptor_sets =
            reinterpret_cast<PFN_vkFreeDescriptorSets>(load_device("vkFreeDescriptorSets"));
        impl_->update_descriptor_sets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(
            load_device("vkUpdateDescriptorSets"));
        impl_->create_semaphore =
            reinterpret_cast<PFN_vkCreateSemaphore>(load_device("vkCreateSemaphore"));
        impl_->destroy_semaphore =
            reinterpret_cast<PFN_vkDestroySemaphore>(load_device("vkDestroySemaphore"));
        impl_->cmd_pipeline_barrier =
            reinterpret_cast<PFN_vkCmdPipelineBarrier>(load_device("vkCmdPipelineBarrier"));
        auto load_device_any = [&](const char* core_name,
                                   const char* ext_name) -> PFN_vkVoidFunction {
            auto function = load_device(core_name);
            if (!function && ext_name != nullptr) {
                function = load_device(ext_name);
            }
            return function;
        };
        if (adapter_info_.synchronization2_enabled) {
            impl_->cmd_pipeline_barrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(
                load_device_any("vkCmdPipelineBarrier2", "vkCmdPipelineBarrier2KHR"));
            impl_->queue_submit2 = reinterpret_cast<PFN_vkQueueSubmit2>(
                load_device_any("vkQueueSubmit2", "vkQueueSubmit2KHR"));
            if (!impl_->cmd_pipeline_barrier2 || !impl_->queue_submit2) {
                adapter_info_.synchronization2_enabled = false;
            }
        }
        if (sparse_feature_requested) {
            impl_->queue_bind_sparse = reinterpret_cast<PFN_vkQueueBindSparse>(
                load_device_any("vkQueueBindSparse", nullptr));
        }
        if (adapter_info_.timeline_semaphore_enabled) {
            impl_->get_semaphore_counter_value =
                reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(load_device_any(
                    "vkGetSemaphoreCounterValue", "vkGetSemaphoreCounterValueKHR"));
            impl_->wait_semaphores = reinterpret_cast<PFN_vkWaitSemaphores>(
                load_device_any("vkWaitSemaphores", "vkWaitSemaphoresKHR"));
            impl_->signal_semaphore = reinterpret_cast<PFN_vkSignalSemaphore>(
                load_device_any("vkSignalSemaphore", "vkSignalSemaphoreKHR"));
            if (!impl_->get_semaphore_counter_value || !impl_->wait_semaphores ||
                !impl_->signal_semaphore) {
                adapter_info_.timeline_semaphore_enabled = false;
            }
        }
        if (adapter_info_.descriptor_buffer_enabled) {
            impl_->get_buffer_device_address = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
                load_device_any("vkGetBufferDeviceAddress", "vkGetBufferDeviceAddressKHR"));
            if (!impl_->get_buffer_device_address) {
                impl_->get_buffer_device_address =
                    reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
                        load_device("vkGetBufferDeviceAddressEXT"));
            }
            impl_->get_descriptor_layout_size =
                reinterpret_cast<PFN_vkGetDescriptorSetLayoutSizeEXT>(
                    load_device("vkGetDescriptorSetLayoutSizeEXT"));
            impl_->get_descriptor_layout_binding_offset =
                reinterpret_cast<PFN_vkGetDescriptorSetLayoutBindingOffsetEXT>(
                    load_device("vkGetDescriptorSetLayoutBindingOffsetEXT"));
            impl_->get_descriptor = reinterpret_cast<PFN_vkGetDescriptorEXT>(
                load_device("vkGetDescriptorEXT"));
            impl_->cmd_bind_descriptor_buffers =
                reinterpret_cast<PFN_vkCmdBindDescriptorBuffersEXT>(
                    load_device("vkCmdBindDescriptorBuffersEXT"));
            impl_->cmd_set_descriptor_buffer_offsets =
                reinterpret_cast<PFN_vkCmdSetDescriptorBufferOffsetsEXT>(
                    load_device("vkCmdSetDescriptorBufferOffsetsEXT"));
            if (!impl_->get_buffer_device_address || !impl_->get_descriptor_layout_size ||
                !impl_->get_descriptor_layout_binding_offset || !impl_->get_descriptor ||
                !impl_->cmd_bind_descriptor_buffers ||
                !impl_->cmd_set_descriptor_buffer_offsets) {
                adapter_info_.descriptor_buffer_enabled = false;
            }
        }
        if (adapter_info_.push_descriptor_enabled) {
            impl_->cmd_push_descriptor_set =
                reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(
                    load_device_any("vkCmdPushDescriptorSet", "vkCmdPushDescriptorSetKHR"));
            if (!impl_->cmd_push_descriptor_set) {
                adapter_info_.push_descriptor_enabled = false;
            }
        }
        impl_->cmd_bind_pipeline =
            reinterpret_cast<PFN_vkCmdBindPipeline>(load_device("vkCmdBindPipeline"));
        impl_->cmd_bind_descriptor_sets = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(
            load_device("vkCmdBindDescriptorSets"));
        impl_->cmd_set_viewport =
            reinterpret_cast<PFN_vkCmdSetViewport>(load_device("vkCmdSetViewport"));
        impl_->cmd_set_scissor =
            reinterpret_cast<PFN_vkCmdSetScissor>(load_device("vkCmdSetScissor"));
        impl_->cmd_bind_vertex_buffers = reinterpret_cast<PFN_vkCmdBindVertexBuffers>(
            load_device("vkCmdBindVertexBuffers"));
        impl_->cmd_bind_index_buffer =
            reinterpret_cast<PFN_vkCmdBindIndexBuffer>(load_device("vkCmdBindIndexBuffer"));
        impl_->cmd_draw = reinterpret_cast<PFN_vkCmdDraw>(load_device("vkCmdDraw"));
        impl_->cmd_draw_indexed =
            reinterpret_cast<PFN_vkCmdDrawIndexed>(load_device("vkCmdDrawIndexed"));
        impl_->cmd_dispatch =
            reinterpret_cast<PFN_vkCmdDispatch>(load_device("vkCmdDispatch"));
        impl_->cmd_dispatch_indirect =
            reinterpret_cast<PFN_vkCmdDispatchIndirect>(load_device("vkCmdDispatchIndirect"));
        impl_->cmd_draw_indirect =
            reinterpret_cast<PFN_vkCmdDrawIndirect>(load_device("vkCmdDrawIndirect"));
        impl_->cmd_draw_indexed_indirect = reinterpret_cast<PFN_vkCmdDrawIndexedIndirect>(
            load_device("vkCmdDrawIndexedIndirect"));
        impl_->cmd_push_constants =
            reinterpret_cast<PFN_vkCmdPushConstants>(load_device("vkCmdPushConstants"));
        impl_->create_swapchain =
            reinterpret_cast<PFN_vkCreateSwapchainKHR>(load_device("vkCreateSwapchainKHR"));
        impl_->destroy_swapchain =
            reinterpret_cast<PFN_vkDestroySwapchainKHR>(load_device("vkDestroySwapchainKHR"));
        impl_->get_swapchain_images = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(
            load_device("vkGetSwapchainImagesKHR"));
        impl_->acquire_next_image = reinterpret_cast<PFN_vkAcquireNextImageKHR>(
            load_device("vkAcquireNextImageKHR"));
        impl_->queue_present =
            reinterpret_cast<PFN_vkQueuePresentKHR>(load_device("vkQueuePresentKHR"));
        // Issue #1006: the HDR metadata and present wait/timing entry points.
        if (adapter_info_.hdr_metadata_enabled) {
            impl_->set_hdr_metadata = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(
                load_device("vkSetHdrMetadataEXT"));
            if (!impl_->set_hdr_metadata) {
                adapter_info_.hdr_metadata_enabled = false;
            }
        }
        if (adapter_info_.present_wait_enabled) {
            impl_->wait_for_present = reinterpret_cast<PFN_vkWaitForPresentKHR>(
                load_device("vkWaitForPresentKHR"));
            if (!impl_->wait_for_present) {
                adapter_info_.present_wait_enabled = false;
            }
        }
        if (adapter_info_.present_timing_enabled) {
            impl_->set_present_timing_queue_size =
                reinterpret_cast<PFN_vkSetSwapchainPresentTimingQueueSizeEXT>(
                    load_device("vkSetSwapchainPresentTimingQueueSizeEXT"));
            impl_->get_swapchain_timing_properties =
                reinterpret_cast<PFN_vkGetSwapchainTimingPropertiesEXT>(
                    load_device("vkGetSwapchainTimingPropertiesEXT"));
            impl_->get_swapchain_time_domain_properties =
                reinterpret_cast<PFN_vkGetSwapchainTimeDomainPropertiesEXT>(
                    load_device("vkGetSwapchainTimeDomainPropertiesEXT"));
            impl_->get_past_presentation_timing =
                reinterpret_cast<PFN_vkGetPastPresentationTimingEXT>(
                    load_device("vkGetPastPresentationTimingEXT"));
            if (!impl_->set_present_timing_queue_size ||
                !impl_->get_swapchain_timing_properties ||
                !impl_->get_swapchain_time_domain_properties ||
                !impl_->get_past_presentation_timing) {
                adapter_info_.present_timing_enabled = false;
                adapter_info_.present_timing_absolute = false;
                adapter_info_.present_timing_relative = false;
            }
        }
        impl_->cmd_copy_image_to_buffer = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(
            load_device("vkCmdCopyImageToBuffer"));
        // Dynamic rendering is core in Vulkan 1.3 and an extension before it:
        // the extension name is preferred, the core one is the fallback.
        impl_->cmd_begin_rendering = reinterpret_cast<PFN_vkCmdBeginRendering>(
            load_device("vkCmdBeginRenderingKHR"));
        if (!impl_->cmd_begin_rendering) {
            impl_->cmd_begin_rendering =
                reinterpret_cast<PFN_vkCmdBeginRendering>(load_device("vkCmdBeginRendering"));
        }
        impl_->cmd_end_rendering = reinterpret_cast<PFN_vkCmdEndRendering>(
            load_device("vkCmdEndRenderingKHR"));
        if (!impl_->cmd_end_rendering) {
            impl_->cmd_end_rendering =
                reinterpret_cast<PFN_vkCmdEndRendering>(load_device("vkCmdEndRendering"));
        }
        // Stage F60: the mesh dispatch command. The device-level entry point
        // only exists when VK_EXT_mesh_shader was enabled at device creation.
        if (adapter_info_.mesh_shader_enabled) {
            impl_->cmd_draw_mesh_tasks = reinterpret_cast<PFN_vkCmdDrawMeshTasksEXT>(
                load_device("vkCmdDrawMeshTasksEXT"));
            if (!impl_->cmd_draw_mesh_tasks) {
                // A driver that enabled the extension but does not serve the
                // command loses the path, the same way a refused feature does.
                adapter_info_.mesh_shader_enabled = false;
            }
        }
#if !defined(_WIN32)
        if (has_dma_buf_ext) {
            impl_->get_memory_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
                load_device("vkGetMemoryFdPropertiesKHR"));
        }
#endif
    } else {
        adapter_info_.synchronization2_enabled = false;
        adapter_info_.timeline_semaphore_enabled = false;
        adapter_info_.descriptor_buffer_enabled = false;
        adapter_info_.push_descriptor_enabled = false;
        adapter_info_.hdr_metadata_enabled = false;
        adapter_info_.present_wait_enabled = false;
        adapter_info_.present_timing_enabled = false;
        adapter_info_.present_timing_absolute = false;
        adapter_info_.present_timing_relative = false;
    }
    impl_->present_telemetry.present_wait_enabled = adapter_info_.present_wait_enabled;
    impl_->present_telemetry.present_timing_enabled = adapter_info_.present_timing_enabled;
    if (sparse_feature_requested && impl_->queue_bind_sparse && impl_->sparse_queue) {
        adapter_info_.sparse_binding_enabled = true;
    } else {
        impl_->sparse_queue = nullptr;
        impl_->queue_bind_sparse = nullptr;
        adapter_info_.sparse_binding_enabled = false;
    }

    // Issue #1005: configure the two slab tiers and choose their memory types.
    // Card memory must be device local and not host visible; ReBAR/upload
    // memory is host visible and coherent, preferring a device-local heap.
    impl_->card_heap.Configure(gpu::vk::kVulkanDeviceLocalSlabBytes, 256u);
    impl_->rebar_heap.Configure(gpu::vk::kVulkanReBarSlabBytes, gpu::vk::kVulkanSparsePage64K);
    impl_->card_memory_type = 0xFFFFFFFFu;
    impl_->rebar_memory_type = 0xFFFFFFFFu;
    impl_->card_memory_type_valid = false;
    impl_->rebar_memory_type_valid = false;
    if (impl_->get_mem_props) {
        VkPhysicalDeviceMemoryProperties mem_props{};
        impl_->get_mem_props(impl_->physical_device, &mem_props);
        uint32_t rebar_fallback = 0xFFFFFFFFu;
        bool rebar_fallback_valid = false;
        for (uint32_t i = 0; i < mem_props.memoryTypeCount && i < 32u; ++i) {
            const VkFlags flags = mem_props.memoryTypes[i].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 &&
                (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0 &&
                !impl_->card_memory_type_valid) {
                impl_->card_memory_type = i;
                impl_->card_memory_type_valid = true;
            }
            if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0 &&
                (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0) {
                if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
                    if (!impl_->rebar_memory_type_valid) {
                        impl_->rebar_memory_type = i;
                        impl_->rebar_memory_type_valid = true;
                    }
                } else if (!rebar_fallback_valid) {
                    rebar_fallback = i;
                    rebar_fallback_valid = true;
                }
            }
        }
        if (!impl_->rebar_memory_type_valid && rebar_fallback_valid) {
            impl_->rebar_memory_type = rebar_fallback;
            impl_->rebar_memory_type_valid = true;
        }
    }
    {
        std::lock_guard<std::mutex> heap_lock(impl_->heap_mutex);
        impl_->suballocated_allocations = 0;
        impl_->direct_allocations = 0;
        impl_->trimmed_slabs = 0;
        impl_->trimmed_bytes = 0;
    }
    impl_->sparse_bound_bytes = 0;

    // Issue #1003: one monotonic timeline semaphore per queue. It starts at 0
    // and carries the host signal/wait and device-to-device submit ordering.
    if (adapter_info_.timeline_semaphore_enabled && impl_->create_semaphore &&
        impl_->destroy_semaphore) {
        VkSemaphoreTypeCreateInfo type_info{};
        type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type_info.initialValue = 0;
        VkSemaphoreCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        sci.pNext = &type_info;
        VkSemaphore timeline = nullptr;
        if (impl_->create_semaphore(impl_->device, &sci, nullptr, &timeline) == VK_SUCCESS &&
            timeline) {
            impl_->queue_timeline = timeline;
            impl_->queue_timeline_value = 0;
        } else {
            adapter_info_.timeline_semaphore_enabled = false;
        }
    } else {
        adapter_info_.timeline_semaphore_enabled = false;
    }

    return Status::Ok();
}

void VulkanBackend::Shutdown() {
    if (!impl_) return;
    if (impl_->device && impl_->destroy_semaphore && impl_->queue_timeline) {
        impl_->destroy_semaphore(impl_->device, impl_->queue_timeline, nullptr);
    }
    impl_->queue_timeline = nullptr;
    impl_->queue_timeline_value = 0;
    if (impl_->device) {
        // Issue #1061: retired swapchain sync objects are waited on and
        // destroyed before the device itself goes away.
        impl_->ReapRetiredSwapchainSync(5000000000ull, true);
    }
    if (impl_->device && impl_->free_mem) {
        std::vector<void*> drained_handles;
        {
            std::lock_guard<std::mutex> heap_lock(impl_->heap_mutex);
            for (gpu::vk::VulkanSlabHeap* heap : {&impl_->card_heap, &impl_->rebar_heap}) {
                const gpu::vk::VulkanSlabTrim drained = heap->DrainAll();
                drained_handles.insert(drained_handles.end(), drained.handles.begin(),
                                       drained.handles.end());
            }
        }
        for (void* handle : drained_handles) {
            impl_->free_mem(impl_->device, static_cast<VkDeviceMemory>(handle), nullptr);
        }
    }
    if (impl_->device && impl_->destroy_device) {
        impl_->destroy_device(impl_->device, nullptr);
    }
    impl_->device = nullptr;
    impl_->queue = nullptr;
    impl_->sparse_queue = nullptr;
    impl_->sparse_queue_family = 0;
    impl_->queue_bind_sparse = nullptr;
    impl_->card_memory_type_valid = false;
    impl_->rebar_memory_type_valid = false;
    impl_->cmd_pipeline_barrier2 = nullptr;
    impl_->queue_submit2 = nullptr;
    impl_->get_semaphore_counter_value = nullptr;
    impl_->wait_semaphores = nullptr;
    impl_->signal_semaphore = nullptr;
    impl_->get_buffer_device_address = nullptr;
    impl_->get_descriptor_layout_size = nullptr;
    impl_->get_descriptor_layout_binding_offset = nullptr;
    impl_->get_descriptor = nullptr;
    impl_->cmd_bind_descriptor_buffers = nullptr;
    impl_->cmd_set_descriptor_buffer_offsets = nullptr;
    impl_->cmd_push_descriptor_set = nullptr;
    impl_->descriptor_buffer_props = {};
    impl_->sampler_interner = gpu::vk::SamplerDescriptorInterner{};
    impl_->set_hdr_metadata = nullptr;
    impl_->get_surface_capabilities2 = nullptr;
    impl_->wait_for_present = nullptr;
    impl_->set_present_timing_queue_size = nullptr;
    impl_->get_swapchain_timing_properties = nullptr;
    impl_->get_swapchain_time_domain_properties = nullptr;
    impl_->get_past_presentation_timing = nullptr;
    impl_->present_telemetry = {};
    if (impl_->instance && impl_->destroy_instance) {
        impl_->destroy_instance(impl_->instance, nullptr);
    }
    impl_->instance = nullptr;
    impl_->physical_device = nullptr;
#if defined(_WIN32)
    if (impl_->vkd3d) FreeLibrary(impl_->vkd3d);
    if (impl_->loader) FreeLibrary(impl_->loader);
#else
    if (impl_->vkd3d) dlclose(impl_->vkd3d);
    if (impl_->loader) dlclose(impl_->loader);
#endif
    impl_->vkd3d = nullptr;
    impl_->loader = nullptr;
    impl_->get_instance_proc = nullptr;
    adapter_info_ = {};
}

bool VulkanBackend::IsInitialized() const noexcept {
    return impl_ && impl_->device != nullptr && impl_->queue != nullptr;
}

Status VulkanBackend::VerifyCommandSubmission() {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (!impl_->create_cmd_pool || !impl_->destroy_cmd_pool ||
        !impl_->alloc_cmd_bufs || !impl_->free_cmd_bufs ||
        !impl_->begin_cmd_buf || !impl_->end_cmd_buf ||
        !impl_->create_fence || !impl_->destroy_fence ||
        !impl_->wait_for_fences ||
        (!impl_->queue_submit && !impl_->queue_submit2)) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan command/sync functions");
    }

    VkCommandPool pool = nullptr;
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = impl_->queue_family;
    if (impl_->create_cmd_pool(impl_->device, &pci, nullptr, &pool) != VK_SUCCESS || !pool) {
        return Status::Error(StatusCode::DeviceError, "vkCreateCommandPool failed");
    }

    VkCommandBuffer cmd = nullptr;
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (impl_->alloc_cmd_bufs(impl_->device, &ai, &cmd) != VK_SUCCESS || !cmd) {
        impl_->destroy_cmd_pool(impl_->device, pool, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkAllocateCommandBuffers failed");
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult vr = impl_->begin_cmd_buf(cmd, &bi);
    if (vr == VK_SUCCESS) vr = impl_->end_cmd_buf(cmd);

    VkFence fence = nullptr;
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vr == VK_SUCCESS) vr = impl_->create_fence(impl_->device, &fci, nullptr, &fence);

    if (vr == VK_SUCCESS && fence) {
        vr = impl_->SubmitCommandBuffer(cmd, fence);
        if (vr == VK_SUCCESS) {
            vr = impl_->wait_for_fences(impl_->device, 1, &fence, 1u, 5000000000ull);
        }
    }

    if (fence) impl_->destroy_fence(impl_->device, fence, nullptr);
    impl_->free_cmd_bufs(impl_->device, pool, 1, &cmd);
    impl_->destroy_cmd_pool(impl_->device, pool, nullptr);

    return vr == VK_SUCCESS ? Status::Ok()
                            : Status::Error(StatusCode::DeviceError, "Vulkan command submission failed");
}

Status VulkanBackend::VerifyBufferRoundTrip(uint32_t byte_size) {
    if (!IsInitialized() || byte_size == 0) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (!impl_->get_mem_props || !impl_->create_buffer || !impl_->destroy_buffer ||
        !impl_->get_buf_mem_reqs || !impl_->alloc_mem || !impl_->free_mem ||
        !impl_->bind_buf_mem || !impl_->map_mem || !impl_->unmap_mem || !impl_->cmd_copy_buffer) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan buffer/memory functions");
    }

    VkPhysicalDeviceMemoryProperties mem_props{};
    impl_->get_mem_props(impl_->physical_device, &mem_props);
    auto find_mem_type = [&](uint32_t type_bits, VkFlags req) -> int32_t {
        for (uint32_t i = 0; i < mem_props.memoryTypeCount && i < 32u; ++i) {
            if ((type_bits & (1u << i)) &&
                (mem_props.memoryTypes[i].propertyFlags & req) == req) {
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    };

    VkBuffer src_buf = nullptr, dst_buf = nullptr;
    VkDeviceMemory src_mem = nullptr, dst_mem = nullptr;
    VkCommandPool pool = nullptr;
    VkCommandBuffer cmd = nullptr;
    VkFence fence = nullptr;
    auto cleanup = [&]() {
        if (fence) impl_->destroy_fence(impl_->device, fence, nullptr);
        if (cmd && pool) impl_->free_cmd_bufs(impl_->device, pool, 1, &cmd);
        if (pool) impl_->destroy_cmd_pool(impl_->device, pool, nullptr);
        if (dst_buf) impl_->destroy_buffer(impl_->device, dst_buf, nullptr);
        if (src_buf) impl_->destroy_buffer(impl_->device, src_buf, nullptr);
        if (dst_mem) impl_->free_mem(impl_->device, dst_mem, nullptr);
        if (src_mem) impl_->free_mem(impl_->device, src_mem, nullptr);
    };

    auto make_buf = [&](VkFlags usage, VkBuffer& out_b, VkDeviceMemory& out_m) -> bool {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = byte_size;
        bci.usage = usage;
        if (impl_->create_buffer(impl_->device, &bci, nullptr, &out_b) != VK_SUCCESS || !out_b) return false;
        VkMemoryRequirements reqs{};
        impl_->get_buf_mem_reqs(impl_->device, out_b, &reqs);
        const int32_t mtype = find_mem_type(
            reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mtype < 0) return false;
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = reqs.size;
        mai.memoryTypeIndex = static_cast<uint32_t>(mtype);
        if (impl_->alloc_mem(impl_->device, &mai, nullptr, &out_m) != VK_SUCCESS || !out_m) return false;
        return impl_->bind_buf_mem(impl_->device, out_b, out_m, 0) == VK_SUCCESS;
    };

    if (!make_buf(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, src_buf, src_mem) ||
        !make_buf(VK_BUFFER_USAGE_TRANSFER_DST_BIT, dst_buf, dst_mem)) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "Vulkan buffer allocation failed");
    }

    void* mapped = nullptr;
    if (impl_->map_mem(impl_->device, src_mem, 0, byte_size, 0, &mapped) != VK_SUCCESS || !mapped) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "vkMapMemory(src) failed");
    }
    auto* src_bytes = static_cast<uint8_t*>(mapped);
    for (uint32_t i = 0; i < byte_size; ++i) {
        src_bytes[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }
    impl_->unmap_mem(impl_->device, src_mem);

    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = impl_->queue_family;
    if (impl_->create_cmd_pool(impl_->device, &pci, nullptr, &pool) != VK_SUCCESS || !pool) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "vkCreateCommandPool failed");
    }
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (impl_->alloc_cmd_bufs(impl_->device, &ai, &cmd) != VK_SUCCESS || !cmd) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "vkAllocateCommandBuffers failed");
    }

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult vr = impl_->begin_cmd_buf(cmd, &bi);
    if (vr == VK_SUCCESS) {
        VkBufferCopy region{0, 0, byte_size};
        impl_->cmd_copy_buffer(cmd, src_buf, dst_buf, 1, &region);
        vr = impl_->end_cmd_buf(cmd);
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vr == VK_SUCCESS) vr = impl_->create_fence(impl_->device, &fci, nullptr, &fence);
    if (vr == VK_SUCCESS && fence) {
        vr = impl_->SubmitCommandBuffer(cmd, fence);
        if (vr == VK_SUCCESS) vr = impl_->wait_for_fences(impl_->device, 1, &fence, 1u, 5000000000ull);
    }
    if (vr != VK_SUCCESS) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "Vulkan buffer copy submit failed");
    }

    void* dst_mapped = nullptr;
    if (impl_->map_mem(impl_->device, dst_mem, 0, byte_size, 0, &dst_mapped) != VK_SUCCESS || !dst_mapped) {
        cleanup();
        return Status::Error(StatusCode::DeviceError, "vkMapMemory(dst) failed");
    }
    bool match = true;
    const auto* dst_bytes = static_cast<const uint8_t*>(dst_mapped);
    for (uint32_t i = 0; i < byte_size; ++i) {
        if (dst_bytes[i] != static_cast<uint8_t>((i * 37u + 13u) & 0xFFu)) {
            match = false;
            break;
        }
    }
    impl_->unmap_mem(impl_->device, dst_mem);
    cleanup();
    return match ? Status::Ok()
                 : Status::Error(StatusCode::DeviceError, "Vulkan buffer copy verification mismatch");
}


// --- The resources -----------------------------------------------------------

VulkanBackend::Buffer::Buffer(Buffer&& other) noexcept
    : handle_(other.handle_),
      memory_(other.memory_),
      size_(other.size_),
      memory_offset_(other.memory_offset_),
      memory_size_(other.memory_size_),
      memory_slab_(other.memory_slab_),
      memory_pool_(other.memory_pool_),
      owner_(other.owner_) {
    other.handle_ = nullptr;
    other.memory_ = nullptr;
    other.size_ = 0;
    other.memory_offset_ = 0;
    other.memory_size_ = 0;
    other.memory_slab_ = 0;
    other.memory_pool_ = 0;
    other.owner_ = nullptr;
}

VulkanBackend::Buffer& VulkanBackend::Buffer::operator=(Buffer&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        memory_ = other.memory_;
        size_ = other.size_;
        memory_offset_ = other.memory_offset_;
        memory_size_ = other.memory_size_;
        memory_slab_ = other.memory_slab_;
        memory_pool_ = other.memory_pool_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.memory_ = nullptr;
        other.size_ = 0;
        other.memory_offset_ = 0;
        other.memory_size_ = 0;
        other.memory_slab_ = 0;
        other.memory_pool_ = 0;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::Buffer::~Buffer() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_buffer && handle_) {
        impl.destroy_buffer(impl.device, static_cast<VkBuffer>(handle_), nullptr);
    }
    if (impl.device && memory_) {
        impl.FreeResourceMemory(memory_, memory_offset_, memory_size_, memory_slab_, memory_pool_);
    }
}

void* VulkanBackend::Buffer::Map() {
    if (!owner_ || !owner_->impl_ || !memory_) {
        return nullptr;
    }
    Impl& impl = *owner_->impl_;
    if (!impl.map_mem) {
        return nullptr;
    }
    void* mapped = nullptr;
    const uint64_t offset = memory_offset_;
    const uint64_t size = memory_pool_ == 0 ? size_ : memory_size_;
    if (impl.map_mem(impl.device, static_cast<VkDeviceMemory>(memory_), offset, size, 0, &mapped) !=
        VK_SUCCESS) {
        return nullptr;
    }
    return mapped;
}

void VulkanBackend::Buffer::Unmap() {
    if (!owner_ || !owner_->impl_ || !memory_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.unmap_mem) {
        impl.unmap_mem(impl.device, static_cast<VkDeviceMemory>(memory_));
    }
}

bool VulkanBackend::Buffer::Write(const void* data, uint64_t size) {
    if (!data || size == 0 || size > size_) {
        return false;
    }
    void* mapped = Map();
    if (!mapped) {
        return false;
    }
    std::memcpy(mapped, data, static_cast<size_t>(size));
    Unmap();
    return true;
}

VulkanBackend::Image::Image(Image&& other) noexcept
    : handle_(other.handle_),
      memory_(other.memory_),
      view_(other.view_),
      width_(other.width_),
      height_(other.height_),
      format_(other.format_),
      memory_offset_(other.memory_offset_),
      memory_size_(other.memory_size_),
      memory_slab_(other.memory_slab_),
      memory_pool_(other.memory_pool_),
      owner_(other.owner_) {
    other.handle_ = nullptr;
    other.memory_ = nullptr;
    other.view_ = nullptr;
    other.width_ = 0;
    other.height_ = 0;
    other.format_ = 0;
    other.memory_offset_ = 0;
    other.memory_size_ = 0;
    other.memory_slab_ = 0;
    other.memory_pool_ = 0;
    other.owner_ = nullptr;
}

VulkanBackend::Image& VulkanBackend::Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        memory_ = other.memory_;
        view_ = other.view_;
        width_ = other.width_;
        height_ = other.height_;
        format_ = other.format_;
        memory_offset_ = other.memory_offset_;
        memory_size_ = other.memory_size_;
        memory_slab_ = other.memory_slab_;
        memory_pool_ = other.memory_pool_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.memory_ = nullptr;
        other.view_ = nullptr;
        other.width_ = 0;
        other.height_ = 0;
        other.format_ = 0;
        other.memory_offset_ = 0;
        other.memory_size_ = 0;
        other.memory_slab_ = 0;
        other.memory_pool_ = 0;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::Image::~Image() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_image_view && view_) {
        impl.destroy_image_view(impl.device, static_cast<VkImageView>(view_), nullptr);
    }
    if (impl.device && impl.destroy_image && handle_) {
        impl.destroy_image(impl.device, static_cast<VkImage>(handle_), nullptr);
    }
    if (impl.device && memory_) {
        impl.FreeResourceMemory(memory_, memory_offset_, memory_size_, memory_slab_, memory_pool_);
    }
}

VulkanBackend::Sampler::Sampler(Sampler&& other) noexcept
    : handle_(other.handle_), owner_(other.owner_) {
    other.handle_ = nullptr;
    other.owner_ = nullptr;
}

VulkanBackend::Sampler& VulkanBackend::Sampler::operator=(Sampler&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::Sampler::~Sampler() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_sampler && handle_) {
        impl.destroy_sampler(impl.device, static_cast<VkSampler>(handle_), nullptr);
    }
}

Status VulkanBackend::CreateBuffer(const BufferDesc& desc, Buffer& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (desc.size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "the buffer has no size");
    }
    Impl& impl = *impl_;
    if (!impl.create_buffer || !impl.get_buf_mem_reqs || !impl.alloc_mem || !impl.bind_buf_mem) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan buffer functions");
    }

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = desc.size;
    bci.usage = desc.usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (adapter_info_.descriptor_buffer_enabled) {
        bci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    VkBuffer buffer = nullptr;
    if (impl.create_buffer(impl.device, &bci, nullptr, &buffer) != VK_SUCCESS || !buffer) {
        return Status::Error(StatusCode::DeviceError, "vkCreateBuffer failed");
    }

    VkMemoryRequirements reqs{};
    impl.get_buf_mem_reqs(impl.device, buffer, &reqs);
    Impl::MemoryAllocation allocation;
    if (!impl.AllocateResourceMemory(desc.host_visible, desc.device_local, reqs,
                                     &allocation)) {
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "no suitable Vulkan memory type or allocation failed");
    }
    const VkDeviceMemory memory = static_cast<VkDeviceMemory>(allocation.memory);
    if (impl.bind_buf_mem(impl.device, buffer, memory, allocation.offset) != VK_SUCCESS) {
        impl.FreeResourceMemory(allocation.memory, allocation.offset, allocation.size,
                                allocation.slab_index, allocation.pool);
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkBindBufferMemory failed");
    }
    out.handle_ = buffer;
    out.memory_ = allocation.memory;
    out.size_ = desc.size;
    out.memory_offset_ = allocation.offset;
    out.memory_size_ = allocation.size;
    out.memory_slab_ = allocation.slab_index;
    out.memory_pool_ = allocation.pool;
    out.owner_ = this;
    return Status::Ok();
}

#if defined(__linux__)
// Stage F60: a guest region's dma-buf (a /dev/udmabuf creation) becomes the
// memory of a buffer. The pages are the guest's own, so a recording thread
// writes through its mapping and the GPU reads the same bytes, with no
// user-pinning round trip on the way in. On a failed import the fd stays the
// caller's; on a successful one the device owns it.
Status VulkanBackend::CreateBufferFromDmaBuf(const BufferDesc& desc, int fd, Buffer& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (fd < 0) {
        return Status::Error(StatusCode::InvalidArgument, "the dma-buf fd is not open");
    }
    if (desc.size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "the buffer has no size");
    }
    Impl& impl = *impl_;
    if (!impl.create_buffer || !impl.get_buf_mem_reqs || !impl.alloc_mem ||
        !impl.bind_buf_mem || !impl.get_memory_fd_props) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no dma-buf import to allocate from");
    }

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = desc.size;
    bci.usage = desc.usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (adapter_info_.descriptor_buffer_enabled) {
        bci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    VkBuffer buffer = nullptr;
    if (impl.create_buffer(impl.device, &bci, nullptr, &buffer) != VK_SUCCESS || !buffer) {
        return Status::Error(StatusCode::DeviceError, "vkCreateBuffer failed");
    }

    VkMemoryRequirements reqs{};
    impl.get_buf_mem_reqs(impl.device, buffer, &reqs);
    VkMemoryFdPropertiesKHR fd_props{};
    fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if (impl.get_memory_fd_props(impl.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd,
                                 &fd_props) != VK_SUCCESS) {
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError,
                             "the dma-buf fd is not one this device imports");
    }
    // The memory type has to be one the fd offers and the buffer accepts; the
    // guest memory is written by the CPU, so coherence is required, and on a
    // UMA host the same pages are device local too.
    const uint32_t type_bits = reqs.memoryTypeBits & fd_props.memoryTypeBits;
    const int32_t mtype = FindMemoryType(
        impl.physical_device, impl.get_mem_props, type_bits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        desc.device_local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0u);
    if (mtype < 0) {
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError,
                             "no memory type serves both the buffer and the dma-buf");
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = reqs.size;
    mai.memoryTypeIndex = static_cast<uint32_t>(mtype);
    VkImportMemoryFdInfoKHR import{};
    import.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import.fd = fd;
    mai.pNext = &import;
    VkDeviceMemory memory = nullptr;
    if (impl.alloc_mem(impl.device, &mai, nullptr, &memory) != VK_SUCCESS || !memory) {
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "the dma-buf import failed to allocate");
    }
    if (impl.bind_buf_mem(impl.device, buffer, memory, 0) != VK_SUCCESS) {
        impl.free_mem(impl.device, memory, nullptr);
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkBindBufferMemory failed");
    }
    out.handle_ = buffer;
    out.memory_ = memory;
    out.size_ = desc.size;
    out.owner_ = this;
    return Status::Ok();
}
#endif  // defined(__linux__)

Status VulkanBackend::CreateImage(const ImageDesc& desc, Image& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (desc.width == 0 || desc.height == 0 || desc.format == gpu::vk::kFormatUndefined) {
        return Status::Error(StatusCode::InvalidArgument, "the texture has no size or format");
    }
    Impl& impl = *impl_;
    if (!impl.create_image || !impl.create_image_view || !impl.get_image_mem_reqs ||
        !impl.alloc_mem || !impl.bind_image_mem) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan image functions");
    }

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = gpu::vk::kImageType2D;
    ici.format = desc.format;
    ici.extent[0] = desc.width;
    ici.extent[1] = desc.height;
    ici.extent[2] = desc.depth;
    ici.mipLevels = 1;
    ici.arrayLayers = desc.cube ? 6u : 1u;
    ici.samples = desc.samples;
    ici.tiling = gpu::vk::kImageTilingOptimal;
    ici.usage = desc.usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = gpu::vk::kImageLayoutUndefined;
    VkImage image = nullptr;
    if (impl.create_image(impl.device, &ici, nullptr, &image) != VK_SUCCESS || !image) {
        return Status::Error(StatusCode::DeviceError, "vkCreateImage failed");
    }

    VkMemoryRequirements reqs{};
    impl.get_image_mem_reqs(impl.device, image, &reqs);
    Impl::MemoryAllocation allocation;
    if (!impl.AllocateResourceMemory(false, true, reqs, &allocation)) {
        impl.destroy_image(impl.device, image, nullptr);
        return Status::Error(StatusCode::DeviceError, "no suitable Vulkan memory type or allocation failed");
    }
    const VkDeviceMemory memory = static_cast<VkDeviceMemory>(allocation.memory);
    if (impl.bind_image_mem(impl.device, image, memory, allocation.offset) != VK_SUCCESS) {
        impl.FreeResourceMemory(allocation.memory, allocation.offset, allocation.size,
                                allocation.slab_index, allocation.pool);
        impl.destroy_image(impl.device, image, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkBindImageMemory failed");
    }

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = image;
    vci.viewType = desc.cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = desc.format;
    vci.subresourceRange.aspectMask = AspectMaskForFormat(desc.format, desc.depth_stencil);
    vci.subresourceRange.baseMipLevel = 0;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.baseArrayLayer = 0;
    vci.subresourceRange.layerCount = desc.cube ? 6u : 1u;
    VkImageView view = nullptr;
    if (impl.create_image_view(impl.device, &vci, nullptr, &view) != VK_SUCCESS || !view) {
        impl.FreeResourceMemory(allocation.memory, allocation.offset, allocation.size,
                                allocation.slab_index, allocation.pool);
        impl.destroy_image(impl.device, image, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateImageView failed");
    }
    out.handle_ = image;
    out.memory_ = allocation.memory;
    out.view_ = view;
    out.width_ = desc.width;
    out.height_ = desc.height;
    out.format_ = desc.format;
    out.memory_offset_ = allocation.offset;
    out.memory_size_ = allocation.size;
    out.memory_slab_ = allocation.slab_index;
    out.memory_pool_ = allocation.pool;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::CreateSampler(uint32_t filter, uint32_t address_mode, Sampler& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!impl.create_sampler) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan sampler functions");
    }
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = filter;
    sci.minFilter = filter;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = address_mode;
    sci.addressModeV = address_mode;
    sci.addressModeW = address_mode;
    sci.maxAnisotropy = 1.0f;
    sci.minLod = 0.0f;
    sci.maxLod = 0.0f;
    sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler sampler = nullptr;
    if (impl.create_sampler(impl.device, &sci, nullptr, &sampler) != VK_SUCCESS || !sampler) {
        return Status::Error(StatusCode::DeviceError, "vkCreateSampler failed");
    }
    out.handle_ = sampler;
    out.owner_ = this;
    return Status::Ok();
}

// --- The descriptors ---------------------------------------------------------

VulkanBackend::DescriptorSetLayout::DescriptorSetLayout(DescriptorSetLayout&& other) noexcept
    : handle_(other.handle_), owner_(other.owner_) {
    other.handle_ = nullptr;
    other.owner_ = nullptr;
}

VulkanBackend::DescriptorSetLayout& VulkanBackend::DescriptorSetLayout::operator=(
    DescriptorSetLayout&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::DescriptorSetLayout::~DescriptorSetLayout() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_descriptor_set_layout && handle_) {
        impl.destroy_descriptor_set_layout(impl.device,
                                           static_cast<VkDescriptorSetLayout>(handle_), nullptr);
    }
}

VulkanBackend::DescriptorPool::DescriptorPool(DescriptorPool&& other) noexcept
    : handle_(other.handle_), owner_(other.owner_) {
    other.handle_ = nullptr;
    other.owner_ = nullptr;
}

VulkanBackend::DescriptorPool& VulkanBackend::DescriptorPool::operator=(DescriptorPool&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::DescriptorPool::~DescriptorPool() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_descriptor_pool && handle_) {
        impl.destroy_descriptor_pool(impl.device, static_cast<VkDescriptorPool>(handle_), nullptr);
    }
}

VulkanBackend::DescriptorSet::DescriptorSet(DescriptorSet&& other) noexcept
    : handle_(other.handle_), owner_(other.owner_) {
    other.handle_ = nullptr;
    other.owner_ = nullptr;
}

VulkanBackend::DescriptorSet& VulkanBackend::DescriptorSet::operator=(DescriptorSet&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::DescriptorSet::~DescriptorSet() = default;

Status VulkanBackend::CreateDescriptorSetLayout(const std::vector<DescriptorBinding>& bindings,
                                                DescriptorSetLayout& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!impl.create_descriptor_set_layout) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
    layout_bindings.reserve(bindings.size());
    for (const DescriptorBinding& binding : bindings) {
        VkDescriptorSetLayoutBinding entry{};
        entry.binding = binding.binding;
        entry.descriptorType = binding.descriptor_type;
        entry.descriptorCount = binding.count;
        entry.stageFlags = binding.stages;
        layout_bindings.push_back(entry);
    }
    VkDescriptorSetLayoutCreateInfo lci{};
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.bindingCount = static_cast<uint32_t>(layout_bindings.size());
    lci.pBindings = layout_bindings.data();
    VkDescriptorSetLayout layout = nullptr;
    if (impl.create_descriptor_set_layout(impl.device, &lci, nullptr, &layout) != VK_SUCCESS ||
        !layout) {
        return Status::Error(StatusCode::DeviceError, "vkCreateDescriptorSetLayout failed");
    }
    out.handle_ = layout;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::CreateDescriptorPool(uint32_t max_sets,
                                           const std::vector<DescriptorBinding>& bindings,
                                           DescriptorPool& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!impl.create_descriptor_pool) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    // One pool size per descriptor type of the layout.
    std::vector<VkDescriptorPoolSize> sizes;
    for (const DescriptorBinding& binding : bindings) {
        bool found = false;
        for (VkDescriptorPoolSize& size : sizes) {
            if (size.type == binding.descriptor_type) {
                size.descriptorCount += binding.count * max_sets;
                found = true;
                break;
            }
        }
        if (!found) {
            VkDescriptorPoolSize size{};
            size.type = binding.descriptor_type;
            size.descriptorCount = binding.count * max_sets;
            sizes.push_back(size);
        }
    }
    VkDescriptorPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = max_sets;
    pci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    pci.pPoolSizes = sizes.data();
    VkDescriptorPool pool = nullptr;
    if (impl.create_descriptor_pool(impl.device, &pci, nullptr, &pool) != VK_SUCCESS || !pool) {
        return Status::Error(StatusCode::DeviceError, "vkCreateDescriptorPool failed");
    }
    out.handle_ = pool;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::AllocateDescriptorSet(const DescriptorPool& pool,
                                            const DescriptorSetLayout& layout,
                                            DescriptorSet& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!impl.allocate_descriptor_sets) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    VkDescriptorSetAllocateInfo ainfo{};
    ainfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ainfo.descriptorPool = static_cast<VkDescriptorPool>(pool.NativeHandle());
    ainfo.descriptorSetCount = 1;
    const VkDescriptorSetLayout set_layout = static_cast<VkDescriptorSetLayout>(layout.NativeHandle());
    ainfo.pSetLayouts = &set_layout;
    VkDescriptorSet set = nullptr;
    if (impl.allocate_descriptor_sets(impl.device, &ainfo, &set) != VK_SUCCESS || !set) {
        return Status::Error(StatusCode::DeviceError, "vkAllocateDescriptorSets failed");
    }
    out.handle_ = set;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorBuffer(const DescriptorSet& set, uint32_t binding,
                                            uint32_t index, const Buffer& buffer, uint64_t offset,
                                            uint64_t range) {
    Impl& impl = *impl_;
    if (!impl.update_descriptor_sets) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    VkDescriptorBufferInfo info{};
    info.buffer = static_cast<VkBuffer>(buffer.NativeHandle());
    info.offset = offset;
    info.range = range;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = static_cast<VkDescriptorSet>(set.NativeHandle());
    write.dstBinding = binding;
    write.dstArrayElement = index;
    write.descriptorCount = 1;
    write.descriptorType = gpu::vk::kDescriptorTypeStorageBuffer;
    write.pBufferInfo = &info;
    impl.update_descriptor_sets(impl.device, 1, &write, 0, nullptr);
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorImage(const DescriptorSet& set, uint32_t binding,
                                           uint32_t index, const Image& image, uint32_t layout) {
    Impl& impl = *impl_;
    if (!impl.update_descriptor_sets) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    VkDescriptorImageInfo info{};
    info.sampler = nullptr;
    info.imageView = static_cast<VkImageView>(image.NativeView());
    info.imageLayout = layout;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = static_cast<VkDescriptorSet>(set.NativeHandle());
    write.dstBinding = binding;
    write.dstArrayElement = index;
    write.descriptorCount = 1;
    write.descriptorType = gpu::vk::kDescriptorTypeSampledImage;
    write.pImageInfo = &info;
    impl.update_descriptor_sets(impl.device, 1, &write, 0, nullptr);
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorSampler(const DescriptorSet& set, uint32_t binding,
                                             uint32_t index, const Sampler& sampler) {
    Impl& impl = *impl_;
    if (!impl.update_descriptor_sets) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    VkDescriptorImageInfo info{};
    info.sampler = static_cast<VkSampler>(sampler.NativeHandle());
    info.imageView = nullptr;
    info.imageLayout = gpu::vk::kImageLayoutUndefined;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = static_cast<VkDescriptorSet>(set.NativeHandle());
    write.dstBinding = binding;
    write.dstArrayElement = index;
    write.descriptorCount = 1;
    write.descriptorType = gpu::vk::kDescriptorTypeSampler;
    write.pImageInfo = &info;
    impl.update_descriptor_sets(impl.device, 1, &write, 0, nullptr);
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorCombined(const DescriptorSet& set, uint32_t binding,
                                              uint32_t index, const Image& image,
                                              const Sampler& sampler, uint32_t layout) {
    Impl& impl = *impl_;
    if (!impl.update_descriptor_sets) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    VkDescriptorImageInfo info{};
    info.sampler = static_cast<VkSampler>(sampler.NativeHandle());
    info.imageView = static_cast<VkImageView>(image.NativeView());
    info.imageLayout = layout;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = static_cast<VkDescriptorSet>(set.NativeHandle());
    write.dstBinding = binding;
    write.dstArrayElement = index;
    write.descriptorCount = 1;
    write.descriptorType = gpu::vk::kDescriptorTypeCombinedImageSampler;
    write.pImageInfo = &info;
    impl.update_descriptor_sets(impl.device, 1, &write, 0, nullptr);
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorBufferRange(const DescriptorSet& set, uint32_t binding,
                                                 uint32_t first_index, const Buffer& buffer,
                                                 uint64_t offset, uint64_t range,
                                                 uint32_t descriptor_type, uint32_t count) {
    Impl& impl = *impl_;
    if (!impl.update_descriptor_sets) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor functions");
    }
    if (count == 0 || buffer.NativeHandle() == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "a descriptor range needs a buffer");
    }
    // One entry per array slot: the console's bindless table is a run of
    // descriptors, and Vulkan's array write takes the run in one call. The
    // entries are the same buffer at the same offset, which is the null
    // descriptor a sparse table leaves behind; a caller that fills the table
    // writes each slot on its own.
    std::vector<VkDescriptorBufferInfo> infos(count);
    for (VkDescriptorBufferInfo& info : infos) {
        info.buffer = static_cast<VkBuffer>(buffer.NativeHandle());
        info.offset = offset;
        info.range = range;
    }
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = static_cast<VkDescriptorSet>(set.NativeHandle());
    write.dstBinding = binding;
    write.dstArrayElement = first_index;
    write.descriptorCount = count;
    write.descriptorType = descriptor_type;
    write.pBufferInfo = infos.data();
    impl.update_descriptor_sets(impl.device, 1, &write, 0, nullptr);
    return Status::Ok();
}

// --- Descriptor buffers and push descriptors (issue #1004) -------------------

VulkanBackend::DescriptorBuffer::DescriptorBuffer(DescriptorBuffer&& other) noexcept
    : handle_(other.handle_),
      memory_(other.memory_),
      mapped_(other.mapped_),
      size_(other.size_),
      address_(other.address_),
      owner_(other.owner_) {
    other.handle_ = nullptr;
    other.memory_ = nullptr;
    other.mapped_ = nullptr;
    other.size_ = 0;
    other.address_ = 0;
    other.owner_ = nullptr;
}

VulkanBackend::DescriptorBuffer& VulkanBackend::DescriptorBuffer::operator=(
    DescriptorBuffer&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        memory_ = other.memory_;
        mapped_ = other.mapped_;
        size_ = other.size_;
        address_ = other.address_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.memory_ = nullptr;
        other.mapped_ = nullptr;
        other.size_ = 0;
        other.address_ = 0;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::DescriptorBuffer::~DescriptorBuffer() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.unmap_mem && mapped_ && memory_) {
        impl.unmap_mem(impl.device, static_cast<VkDeviceMemory>(memory_));
    }
    if (impl.device && impl.destroy_buffer && handle_) {
        impl.destroy_buffer(impl.device, static_cast<VkBuffer>(handle_), nullptr);
    }
    if (impl.device && impl.free_mem && memory_) {
        impl.free_mem(impl.device, static_cast<VkDeviceMemory>(memory_), nullptr);
    }
}

Status VulkanBackend::CreateDescriptorBuffer(uint64_t size, DescriptorBuffer& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (!adapter_info_.descriptor_buffer_enabled) {
        return Status::Error(StatusCode::DeviceError,
                             "the device does not enable VK_EXT_descriptor_buffer");
    }
    if (size == 0) {
        return Status::Error(StatusCode::InvalidArgument, "the descriptor buffer has no size");
    }
    Impl& impl = *impl_;
    if (!impl.create_buffer || !impl.get_buf_mem_reqs || !impl.alloc_mem ||
        !impl.bind_buf_mem || !impl.map_mem || !impl.get_buffer_device_address) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan descriptor buffer functions");
    }
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VkBuffer buffer = nullptr;
    if (impl.create_buffer(impl.device, &bci, nullptr, &buffer) != VK_SUCCESS || !buffer) {
        return Status::Error(StatusCode::DeviceError, "vkCreateBuffer failed");
    }
    VkMemoryRequirements reqs{};
    impl.get_buf_mem_reqs(impl.device, buffer, &reqs);
    const int32_t mtype = FindMemoryType(
        impl.physical_device, impl.get_mem_props, reqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mtype < 0) {
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "no host-visible descriptor memory type");
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = reqs.size;
    mai.memoryTypeIndex = static_cast<uint32_t>(mtype);
    VkDeviceMemory memory = nullptr;
    if (impl.alloc_mem(impl.device, &mai, nullptr, &memory) != VK_SUCCESS || !memory) {
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkAllocateMemory failed");
    }
    if (impl.bind_buf_mem(impl.device, buffer, memory, 0) != VK_SUCCESS) {
        impl.free_mem(impl.device, memory, nullptr);
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkBindBufferMemory failed");
    }
    void* mapped = nullptr;
    if (impl.map_mem(impl.device, memory, 0, size, 0, &mapped) != VK_SUCCESS || !mapped) {
        impl.free_mem(impl.device, memory, nullptr);
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkMapMemory failed");
    }
    const VkDeviceAddress address = impl.BufferAddress(buffer);
    if (address == 0) {
        if (impl.unmap_mem) impl.unmap_mem(impl.device, memory);
        impl.free_mem(impl.device, memory, nullptr);
        impl.destroy_buffer(impl.device, buffer, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkGetBufferDeviceAddress failed");
    }
    out.handle_ = buffer;
    out.memory_ = memory;
    out.mapped_ = mapped;
    out.size_ = size;
    out.address_ = address;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::CreateDescriptorBufferForLayout(const DescriptorSetLayout& layout,
                                                      DescriptorBuffer& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.get_descriptor_layout_size ||
        !layout.NativeHandle()) {
        return Status::Error(StatusCode::DeviceError,
                             "missing Vulkan descriptor-buffer layout functions");
    }
    VkDeviceSize layout_size = 0;
    impl.get_descriptor_layout_size(impl.device,
                                    static_cast<VkDescriptorSetLayout>(layout.NativeHandle()),
                                    &layout_size);
    const gpu::vk::DescriptorBufferLayoutPlan plan = gpu::vk::PlanDescriptorBufferLayout(
        layout_size, impl.descriptor_buffer_props.offset_alignment, 1u, 0u);
    if (!plan.valid) {
        return Status::Error(StatusCode::DeviceError, "descriptor buffer layout has no size");
    }
    return CreateDescriptorBuffer(plan.total_size, out);
}

Status VulkanBackend::CreateDescriptorBufferLayout(
    const std::vector<DescriptorBinding>& bindings, DescriptorSetLayout& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.create_descriptor_set_layout) {
        return Status::Error(StatusCode::DeviceError,
                             "the device does not enable VK_EXT_descriptor_buffer");
    }
    std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
    layout_bindings.reserve(bindings.size());
    for (const DescriptorBinding& binding : bindings) {
        VkDescriptorSetLayoutBinding entry{};
        entry.binding = binding.binding;
        entry.descriptorType = binding.descriptor_type;
        entry.descriptorCount = binding.count;
        entry.stageFlags = binding.stages;
        layout_bindings.push_back(entry);
    }
    VkDescriptorSetLayoutCreateInfo lci{};
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
    lci.bindingCount = static_cast<uint32_t>(layout_bindings.size());
    lci.pBindings = layout_bindings.data();
    VkDescriptorSetLayout layout = nullptr;
    if (impl.create_descriptor_set_layout(impl.device, &lci, nullptr, &layout) != VK_SUCCESS ||
        !layout) {
        return Status::Error(StatusCode::DeviceError, "vkCreateDescriptorSetLayout failed");
    }
    out.handle_ = layout;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::CreatePushDescriptorSetLayout(
    const std::vector<DescriptorBinding>& bindings, DescriptorSetLayout& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.push_descriptor_enabled || !impl.create_descriptor_set_layout) {
        return Status::Error(StatusCode::DeviceError,
                             "the device does not enable VK_KHR_push_descriptor");
    }
    std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
    layout_bindings.reserve(bindings.size());
    for (const DescriptorBinding& binding : bindings) {
        VkDescriptorSetLayoutBinding entry{};
        entry.binding = binding.binding;
        entry.descriptorType = binding.descriptor_type;
        entry.descriptorCount = binding.count;
        entry.stageFlags = binding.stages;
        layout_bindings.push_back(entry);
    }
    VkDescriptorSetLayoutCreateInfo lci{};
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    lci.bindingCount = static_cast<uint32_t>(layout_bindings.size());
    lci.pBindings = layout_bindings.data();
    VkDescriptorSetLayout layout = nullptr;
    if (impl.create_descriptor_set_layout(impl.device, &lci, nullptr, &layout) != VK_SUCCESS ||
        !layout) {
        return Status::Error(StatusCode::DeviceError, "vkCreateDescriptorSetLayout failed");
    }
    out.handle_ = layout;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorBufferStorage(
    const DescriptorBuffer& descriptor_buffer, const DescriptorSetLayout& layout,
    uint64_t set_offset, uint32_t binding, uint32_t index, const Buffer& buffer,
    uint64_t offset, uint64_t range, uint32_t descriptor_type) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.get_descriptor ||
        !descriptor_buffer.mapped_ || !buffer.NativeHandle()) {
        return Status::Error(StatusCode::DeviceError,
                             "missing Vulkan descriptor-buffer write functions");
    }
    const uint64_t descriptor_size =
        gpu::vk::DescriptorBufferDescriptorSize(impl.descriptor_buffer_props, descriptor_type);
    if (descriptor_type != gpu::vk::kDescriptorTypeStorageBuffer &&
        descriptor_type != gpu::vk::kDescriptorTypeUniformBuffer &&
        descriptor_type != gpu::vk::kDescriptorTypeStorageBufferDynamic &&
        descriptor_type != gpu::vk::kDescriptorTypeUniformBufferDynamic) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the descriptor buffer storage write needs a buffer type");
    }
    uint64_t target_offset = 0;
    if (!impl.ResolveDescriptorBufferSlot(
            static_cast<VkDescriptorSetLayout>(layout.NativeHandle()), set_offset, binding,
            index, descriptor_size, descriptor_buffer.Size(), &target_offset)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the descriptor buffer slot lies outside the layout or buffer");
    }
    const VkDeviceAddress address =
        impl.BufferAddress(static_cast<VkBuffer>(buffer.NativeHandle()));
    if (address == 0) {
        return Status::Error(StatusCode::DeviceError, "vkGetBufferDeviceAddress failed");
    }
    VkDescriptorAddressInfoEXT address_info{};
    address_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT;
    address_info.address = address + offset;
    address_info.range = range;
    address_info.format = 0;
    VkDescriptorGetInfoEXT get{};
    get.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    get.type = descriptor_type;
    if (descriptor_type == gpu::vk::kDescriptorTypeUniformBuffer ||
        descriptor_type == gpu::vk::kDescriptorTypeUniformBufferDynamic) {
        get.data.pUniformBuffer = &address_info;
    } else {
        get.data.pStorageBuffer = &address_info;
    }
    auto* destination = static_cast<uint8_t*>(descriptor_buffer.mapped_) + target_offset;
    impl.get_descriptor(impl.device, &get, static_cast<size_t>(descriptor_size), destination);
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorBufferImage(
    const DescriptorBuffer& descriptor_buffer, const DescriptorSetLayout& layout,
    uint64_t set_offset, uint32_t binding, uint32_t index, const Image& image,
    uint32_t layout_state, uint32_t descriptor_type) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.get_descriptor ||
        !descriptor_buffer.mapped_ || !image.NativeView()) {
        return Status::Error(StatusCode::DeviceError,
                             "missing Vulkan descriptor-buffer write functions");
    }
    const uint64_t descriptor_size =
        gpu::vk::DescriptorBufferDescriptorSize(impl.descriptor_buffer_props, descriptor_type);
    if (descriptor_type != gpu::vk::kDescriptorTypeSampledImage &&
        descriptor_type != gpu::vk::kDescriptorTypeStorageImage) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the descriptor buffer image write needs an image type");
    }
    uint64_t target_offset = 0;
    if (!impl.ResolveDescriptorBufferSlot(
            static_cast<VkDescriptorSetLayout>(layout.NativeHandle()), set_offset, binding,
            index, descriptor_size, descriptor_buffer.Size(), &target_offset)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the descriptor buffer slot lies outside the layout or buffer");
    }
    VkDescriptorImageInfo image_info{};
    image_info.sampler = nullptr;
    image_info.imageView = static_cast<VkImageView>(image.NativeView());
    image_info.imageLayout = layout_state;
    VkDescriptorGetInfoEXT get{};
    get.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    get.type = descriptor_type;
    if (descriptor_type == gpu::vk::kDescriptorTypeStorageImage) {
        get.data.pStorageImage = &image_info;
    } else {
        get.data.pSampledImage = &image_info;
    }
    auto* destination = static_cast<uint8_t*>(descriptor_buffer.mapped_) + target_offset;
    impl.get_descriptor(impl.device, &get, static_cast<size_t>(descriptor_size), destination);
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorBufferSampler(
    const DescriptorBuffer& descriptor_buffer, const DescriptorSetLayout& layout,
    uint64_t set_offset, uint32_t binding, uint32_t index, const Sampler& sampler) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.get_descriptor ||
        !descriptor_buffer.mapped_ || !sampler.NativeHandle()) {
        return Status::Error(StatusCode::DeviceError,
                             "missing Vulkan descriptor-buffer sampler functions");
    }
    const uint64_t descriptor_size = impl.descriptor_buffer_props.sampler_size;
    uint64_t target_offset = 0;
    if (!impl.ResolveDescriptorBufferSlot(
            static_cast<VkDescriptorSetLayout>(layout.NativeHandle()), set_offset, binding,
            index, descriptor_size, descriptor_buffer.Size(), &target_offset)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the descriptor buffer slot lies outside the layout or buffer");
    }
    if (descriptor_size > 0x7FFFFFFFu) {
        return Status::Error(StatusCode::DeviceError, "sampler descriptor is too large to intern");
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(descriptor_size));
    VkSampler native_sampler = static_cast<VkSampler>(sampler.NativeHandle());
    VkDescriptorGetInfoEXT get{};
    get.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    get.type = gpu::vk::kDescriptorTypeSampler;
    get.data.pSampler = &native_sampler;
    impl.get_descriptor(impl.device, &get, bytes.size(), bytes.data());
    const uint32_t slot =
        impl.sampler_interner.Intern(bytes.data(), static_cast<uint32_t>(bytes.size()));
    const uint8_t* interned = impl.sampler_interner.Bytes(slot);
    if (slot == gpu::vk::SamplerDescriptorInterner::kNoSlot || !interned) {
        return Status::Error(StatusCode::DeviceError, "sampler descriptor interning failed");
    }
    std::memcpy(static_cast<uint8_t*>(descriptor_buffer.mapped_) + target_offset, interned,
                static_cast<size_t>(descriptor_size));
    return Status::Ok();
}

Status VulkanBackend::WriteDescriptorBufferCombined(
    const DescriptorBuffer& descriptor_buffer, const DescriptorSetLayout& layout,
    uint64_t set_offset, uint32_t binding, uint32_t index, const Image& image,
    const Sampler& sampler, uint32_t layout_state) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.get_descriptor ||
        !descriptor_buffer.mapped_ || !image.NativeView() || !sampler.NativeHandle()) {
        return Status::Error(StatusCode::DeviceError,
                             "missing Vulkan descriptor-buffer combined functions");
    }
    const uint64_t descriptor_size =
        impl.descriptor_buffer_props.combined_image_sampler_size;
    uint64_t target_offset = 0;
    if (!impl.ResolveDescriptorBufferSlot(
            static_cast<VkDescriptorSetLayout>(layout.NativeHandle()), set_offset, binding,
            index, descriptor_size, descriptor_buffer.Size(), &target_offset)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the descriptor buffer slot lies outside the layout or buffer");
    }
    VkDescriptorImageInfo image_info{};
    image_info.sampler = static_cast<VkSampler>(sampler.NativeHandle());
    image_info.imageView = static_cast<VkImageView>(image.NativeView());
    image_info.imageLayout = layout_state;
    VkDescriptorGetInfoEXT get{};
    get.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    get.type = gpu::vk::kDescriptorTypeCombinedImageSampler;
    get.data.pCombinedImageSampler = &image_info;
    auto* destination = static_cast<uint8_t*>(descriptor_buffer.mapped_) + target_offset;
    impl.get_descriptor(impl.device, &get, static_cast<size_t>(descriptor_size), destination);
    return Status::Ok();
}

void VulkanBackend::CmdBindDescriptorBuffers(CommandList& list, const DescriptorBuffer& buffer) {
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled || !impl.cmd_bind_descriptor_buffers ||
        !list.handle_ || !buffer.handle_ || buffer.address_ == 0) {
        return;
    }
    VkDescriptorBufferBindingInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;
    info.address = buffer.address_;
    info.usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                 VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT;
    impl.cmd_bind_descriptor_buffers(static_cast<VkCommandBuffer>(list.handle_), 1u, &info);
}

void VulkanBackend::CmdSetDescriptorBufferOffsets(CommandList& list, const Pipeline& pipeline,
                                                  uint32_t first_set, uint32_t buffer_index,
                                                  uint64_t offset) {
    Impl& impl = *impl_;
    if (!adapter_info_.descriptor_buffer_enabled ||
        !impl.cmd_set_descriptor_buffer_offsets || !list.handle_ ||
        !pipeline.NativeLayout()) {
        return;
    }
    const uint32_t bind_point = pipeline.IsCompute() ? 1u : 0u;
    const VkDeviceSize vk_offset = offset;
    impl.cmd_set_descriptor_buffer_offsets(
        static_cast<VkCommandBuffer>(list.handle_), bind_point,
        static_cast<VkPipelineLayout>(pipeline.NativeLayout()), first_set, 1u,
        &buffer_index, &vk_offset);
}

void VulkanBackend::CmdPushDescriptorSet(CommandList& list, const Pipeline& pipeline,
                                         uint32_t set,
                                         const std::vector<PushDescriptorWrite>& writes) {
    Impl& impl = *impl_;
    if (!adapter_info_.push_descriptor_enabled || !impl.cmd_push_descriptor_set ||
        !list.handle_ || !pipeline.NativeLayout() || writes.empty()) {
        return;
    }
    std::vector<VkDescriptorBufferInfo> buffer_infos(writes.size());
    std::vector<VkDescriptorImageInfo> image_infos(writes.size());
    std::vector<VkWriteDescriptorSet> vk_writes;
    vk_writes.reserve(writes.size());
    for (size_t i = 0; i < writes.size(); ++i) {
        const PushDescriptorWrite& source = writes[i];
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstBinding = source.binding;
        write.dstArrayElement = source.array_element;
        write.descriptorCount = 1;
        write.descriptorType = source.descriptor_type;
        const bool buffer_type =
            source.descriptor_type == gpu::vk::kDescriptorTypeUniformBuffer ||
            source.descriptor_type == gpu::vk::kDescriptorTypeStorageBuffer ||
            source.descriptor_type == gpu::vk::kDescriptorTypeUniformBufferDynamic ||
            source.descriptor_type == gpu::vk::kDescriptorTypeStorageBufferDynamic;
        if (buffer_type) {
            if (!source.buffer || !source.buffer->NativeHandle()) continue;
            buffer_infos[i].buffer = static_cast<VkBuffer>(source.buffer->NativeHandle());
            buffer_infos[i].offset = source.offset;
            buffer_infos[i].range = source.range;
            write.pBufferInfo = &buffer_infos[i];
        } else if (source.descriptor_type == gpu::vk::kDescriptorTypeSampler) {
            if (!source.sampler || !source.sampler->NativeHandle()) continue;
            image_infos[i].sampler = static_cast<VkSampler>(source.sampler->NativeHandle());
            image_infos[i].imageView = nullptr;
            image_infos[i].imageLayout = gpu::vk::kImageLayoutUndefined;
            write.pImageInfo = &image_infos[i];
        } else if (source.descriptor_type == gpu::vk::kDescriptorTypeSampledImage ||
                   source.descriptor_type == gpu::vk::kDescriptorTypeStorageImage ||
                   source.descriptor_type == gpu::vk::kDescriptorTypeCombinedImageSampler) {
            if (!source.image || !source.image->NativeView()) continue;
            if (source.descriptor_type == gpu::vk::kDescriptorTypeCombinedImageSampler) {
                if (!source.sampler || !source.sampler->NativeHandle()) continue;
                image_infos[i].sampler =
                    static_cast<VkSampler>(source.sampler->NativeHandle());
            } else {
                image_infos[i].sampler = nullptr;
            }
            image_infos[i].imageView = static_cast<VkImageView>(source.image->NativeView());
            image_infos[i].imageLayout = source.image_layout;
            write.pImageInfo = &image_infos[i];
        } else {
            continue;
        }
        vk_writes.push_back(write);
    }
    if (vk_writes.empty()) {
        return;
    }
    const uint32_t bind_point = pipeline.IsCompute() ? 1u : 0u;
    impl.cmd_push_descriptor_set(
        static_cast<VkCommandBuffer>(list.handle_), bind_point,
        static_cast<VkPipelineLayout>(pipeline.NativeLayout()), set,
        static_cast<uint32_t>(vk_writes.size()), vk_writes.data());
}

uint32_t VulkanBackend::DescriptorBufferSamplerInternedCount() const noexcept {
    return impl_ ? impl_->sampler_interner.InternedCount() : 0u;
}

uint32_t VulkanBackend::DescriptorBufferSamplerInterningHits() const noexcept {
    return impl_ ? impl_->sampler_interner.HitCount() : 0u;
}

// --- The pipelines -----------------------------------------------------------

VulkanBackend::Pipeline::Pipeline(Pipeline&& other) noexcept
    : handle_(other.handle_),
      layout_(other.layout_),
      shader_module_(other.shader_module_),
      compute_(other.compute_),
      owner_(other.owner_) {
    other.handle_ = nullptr;
    other.layout_ = nullptr;
    other.shader_module_ = nullptr;
    other.owner_ = nullptr;
}

VulkanBackend::Pipeline& VulkanBackend::Pipeline::operator=(Pipeline&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        layout_ = other.layout_;
        shader_module_ = other.shader_module_;
        compute_ = other.compute_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.layout_ = nullptr;
        other.shader_module_ = nullptr;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::Pipeline::~Pipeline() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_pipeline && handle_) {
        impl.destroy_pipeline(impl.device, static_cast<VkPipeline>(handle_), nullptr);
    }
    if (impl.device && impl.destroy_pipeline_layout && layout_) {
        impl.destroy_pipeline_layout(impl.device, static_cast<VkPipelineLayout>(layout_), nullptr);
    }
    if (impl.device && impl.destroy_shader_module && shader_module_) {
        impl.destroy_shader_module(impl.device, static_cast<VkShaderModule>(shader_module_),
                                   nullptr);
    }
}

Status VulkanBackend::CreateGraphicsPipeline(const GraphicsPipelineDesc& desc,
                                             const DescriptorSetLayout& layout, Pipeline& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    // Stage F60: a mesh pipeline carries the mesh stage instead of the vertex
    // one, and its fragment stage is optional (a depth-only mesh pass has
    // none). A vertex pipeline keeps the old contract: both stages, always.
    const bool mesh_pipeline = !desc.mesh_spirv.empty();
    const bool vertex_present = mesh_pipeline || !desc.vertex_spirv.empty();
    const bool fragment_present = mesh_pipeline || !desc.fragment_spirv.empty();
    if (!vertex_present || !fragment_present) {
        return Status::Error(StatusCode::InvalidArgument, "the pipeline has no shaders");
    }
    Impl& impl = *impl_;
    if (!impl.create_shader_module || !impl.create_graphics_pipelines ||
        !impl.create_pipeline_layout) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan pipeline functions");
    }

    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    const VkDescriptorSetLayout set_layout =
        static_cast<VkDescriptorSetLayout>(layout.NativeHandle());
    plci.pSetLayouts = &set_layout;
    // The console's root 32-bit constants become one push constant range visible
    // to both graphics stages: Vulkan has no per-stage constant bank, and the
    // console's root signature constants are readable from either.
    VkPushConstantRange push_range{};
    if (desc.push_constant_bytes > 0) {
        push_range.stageFlags = gpu::vk::kShaderStageVertexBit | gpu::vk::kShaderStageFragmentBit;
        push_range.offset = 0;
        push_range.size = desc.push_constant_bytes;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &push_range;
    }
    VkPipelineLayout pipeline_layout = nullptr;
    if (impl.create_pipeline_layout(impl.device, &plci, nullptr, &pipeline_layout) != VK_SUCCESS ||
        !pipeline_layout) {
        return Status::Error(StatusCode::DeviceError, "vkCreatePipelineLayout failed");
    }

    VkShaderModule vertex_module = nullptr;
    VkShaderModule fragment_module = nullptr;
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    // Stage F60: on the mesh path the first module is the mesh stage's, built
    // from the mesh SPIR-V; the vertex SPIR-V stays empty there.
    const std::vector<uint32_t>& first_stage_spirv = mesh_pipeline ? desc.mesh_spirv : desc.vertex_spirv;
    smci.codeSize = first_stage_spirv.size() * sizeof(uint32_t);
    smci.pCode = first_stage_spirv.data();
    if (impl.create_shader_module(impl.device, &smci, nullptr, &vertex_module) != VK_SUCCESS) {
        impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateShaderModule(vertex) failed");
    }
    if (!desc.fragment_spirv.empty()) {
        smci.codeSize = desc.fragment_spirv.size() * sizeof(uint32_t);
        smci.pCode = desc.fragment_spirv.data();
        if (impl.create_shader_module(impl.device, &smci, nullptr, &fragment_module) != VK_SUCCESS) {
            impl.destroy_shader_module(impl.device, vertex_module, nullptr);
            impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
            return Status::Error(StatusCode::DeviceError, "vkCreateShaderModule(fragment) failed");
        }
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = mesh_pipeline ? gpu::vk::kShaderStageMeshBit : gpu::vk::kShaderStageVertexBit;
    stages[0].module = vertex_module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = gpu::vk::kShaderStageFragmentBit;
    stages[1].module = fragment_module;
    stages[1].pName = "main";
    uint32_t stage_count = desc.fragment_spirv.empty() ? 1u : 2u;

    // The vertex input (the console's input layout).
    std::vector<VkVertexInputBindingDescription> binding_descriptions;
    for (uint32_t i = 0; i < desc.vertex_binding_count; ++i) {
        VkVertexInputBindingDescription entry{};
        entry.binding = i;
        entry.stride = 0;
        entry.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        binding_descriptions.push_back(entry);
    }
    std::vector<VkVertexInputAttributeDescription> attribute_descriptions;
    attribute_descriptions.reserve(desc.vertex_attributes.size());
    for (const VertexAttribute& attribute : desc.vertex_attributes) {
        VkVertexInputAttributeDescription entry{};
        entry.location = attribute.location;
        entry.binding = attribute.binding;
        entry.format = attribute.format;
        entry.offset = attribute.offset;
        attribute_descriptions.push_back(entry);
    }
    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertex_input.vertexBindingDescriptionCount =
        static_cast<uint32_t>(binding_descriptions.size());
    vertex_input.pVertexBindingDescriptions = binding_descriptions.data();
    vertex_input.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(attribute_descriptions.size());
    vertex_input.pVertexAttributeDescriptions = attribute_descriptions.data();

    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = desc.topology;

    // The viewport and the scissor (the console's viewport array).
    std::vector<VkViewport> viewports(desc.viewport_count ? desc.viewport_count : 1u);
    std::vector<VkRect2D> scissors(desc.viewport_count ? desc.viewport_count : 1u);
    // The viewport and the scissor are dynamic here, but the static state the
    // pipeline is created with still has to name an area the device accepts.
    for (VkViewport& viewport : viewports) {
        viewport.x = 0.0f;
        viewport.y = 0.0f;
        viewport.width = 1.0f;
        viewport.height = 1.0f;
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;
    }
    for (VkRect2D& scissor : scissors) {
        scissor.x = 0;
        scissor.y = 0;
        scissor.width = 1u;
        scissor.height = 1u;
    }
    VkPipelineViewportStateCreateInfo viewport_state{};
    viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport_state.viewportCount = static_cast<uint32_t>(viewports.size());
    viewport_state.pViewports = viewports.data();
    viewport_state.scissorCount = static_cast<uint32_t>(scissors.size());
    viewport_state.pScissors = scissors.data();

    VkPipelineRasterizationStateCreateInfo rasterization{};
    rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = desc.cull_mode;
    rasterization.frontFace = desc.front_face;
    rasterization.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = 1;

    VkPipelineDepthStencilStateCreateInfo depth_stencil{};
    depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depth_stencil.depthTestEnable = desc.depth_test ? 1u : 0u;
    depth_stencil.depthWriteEnable = desc.depth_write ? 1u : 0u;
    depth_stencil.depthCompareOp = desc.depth_compare_op;

    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = desc.blend_enable ? 1u : 0u;
    attachment.srcColorBlendFactor = desc.blend_src_color;
    attachment.dstColorBlendFactor = desc.blend_dst_color;
    attachment.colorBlendOp = desc.blend_color_op;
    attachment.srcAlphaBlendFactor = desc.blend_src_alpha;
    attachment.dstAlphaBlendFactor = desc.blend_dst_alpha;
    attachment.alphaBlendOp = desc.blend_alpha_op;
    attachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
        VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo color_blend{};
    color_blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    color_blend.attachmentCount = 1;
    color_blend.pAttachments = &attachment;

    // The dynamic states: the viewport and the scissor are set while
    // recording (the console sets them per draw).
    std::vector<uint32_t> dynamic_states;
    if (desc.dynamic_viewport) {
        dynamic_states.push_back(gpu::vk::kDynamicStateViewport);
        dynamic_states.push_back(gpu::vk::kDynamicStateScissor);
    }
    if (desc.line_width_dynamic) {
        dynamic_states.push_back(gpu::vk::kDynamicStateLineWidth);
    }
    VkPipelineDynamicStateCreateInfo dynamic_state{};
    dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic_state.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
    dynamic_state.pDynamicStates = dynamic_states.data();

    const uint32_t color_fmt = desc.color_format ? desc.color_format : 37u;
    VkPipelineRenderingCreateInfo rendering_info{};
    rendering_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering_info.viewMask = 0;
    rendering_info.colorAttachmentCount = 1;
    rendering_info.pColorAttachmentFormats = &color_fmt;
    rendering_info.depthAttachmentFormat = desc.depth_format;
    rendering_info.stencilAttachmentFormat = 0;

    // Stage F60, the mesh path: a mesh pipeline takes the mesh stage instead
    // of the vertex one (the vertex input and the input assembly states stay
    // in the create info; the specification ignores them for a mesh stage),
    // and the fragment stage stays optional for a depth-only pass.
    if (mesh_pipeline && !adapter_info_.mesh_shader_enabled) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no VK_EXT_mesh_shader to build a mesh pipeline with");
    }

    // Stage F60, the split path: two VK_EXT_graphics_pipeline_library
    // libraries (vertex input plus pre-rasterization shaders, fragment
    // shader plus fragment output interface) linked into one pipeline.
    if (desc.library_split) {
        if (!adapter_info_.graphics_pipeline_library_enabled) {
            return Status::Error(
                StatusCode::DeviceError,
                "the device has no usable VK_EXT_graphics_pipeline_library for a split pipeline");
        }
        if (mesh_pipeline) {
            return Status::Error(StatusCode::InvalidArgument,
                                 "a mesh pipeline is not split across libraries in this stage");
        }

        VkShaderModuleCreateInfo smci_library{};
        smci_library.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci_library.codeSize = desc.vertex_spirv.size() * sizeof(uint32_t);
        smci_library.pCode = desc.vertex_spirv.data();
        VkShaderModule vertex_module_library = nullptr;
        if (impl.create_shader_module(impl.device, &smci_library, nullptr,
                                      &vertex_module_library) != VK_SUCCESS) {
            impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
            return Status::Error(StatusCode::DeviceError, "vkCreateShaderModule(vertex) failed");
        }
        smci_library.codeSize = desc.fragment_spirv.size() * sizeof(uint32_t);
        smci_library.pCode = desc.fragment_spirv.data();
        VkShaderModule fragment_module_library = nullptr;
        if (impl.create_shader_module(impl.device, &smci_library, nullptr,
                                      &fragment_module_library) != VK_SUCCESS) {
            impl.destroy_shader_module(impl.device, vertex_module_library, nullptr);
            impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
            return Status::Error(StatusCode::DeviceError, "vkCreateShaderModule(fragment) failed");
        }

        VkPipelineShaderStageCreateInfo library_stages[2]{};
        library_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        library_stages[0].stage = gpu::vk::kShaderStageVertexBit;
        library_stages[0].module = vertex_module_library;
        library_stages[0].pName = "main";
        library_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        library_stages[1].stage = gpu::vk::kShaderStageFragmentBit;
        library_stages[1].module = fragment_module_library;
        library_stages[1].pName = "main";

        // Library one: the vertex input interface and the pre-rasterization
        // shaders (the vertex stage, the vertex input, the input assembly, the
        // viewport and the rasterization, with the dynamic states the state
        // owns).
        VkGraphicsPipelineLibraryCreateInfoEXT pre_raster_subset{};
        pre_raster_subset.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
        pre_raster_subset.flags = kGraphicsPipelineLibraryVertexInputInterfaceBit |
                                  kGraphicsPipelineLibraryPreRasterizationShadersBit;
        VkGraphicsPipelineCreateInfo pre_raster{};
        pre_raster.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pre_raster.pNext = &pre_raster_subset;
        pre_raster.flags = kPipelineCreateLibraryBit;
        pre_raster.stageCount = 1;
        pre_raster.pStages = &library_stages[0];
        pre_raster.pVertexInputState = &vertex_input;
        pre_raster.pInputAssemblyState = &assembly;
        pre_raster.pViewportState = &viewport_state;
        pre_raster.pRasterizationState = &rasterization;
        pre_raster.pDynamicState = &dynamic_state;
        pre_raster.layout = pipeline_layout;
        VkPipeline pre_raster_library = nullptr;
        VkResult vr_library = impl.create_graphics_pipelines(impl.device, nullptr, 1, &pre_raster,
                                                             nullptr, &pre_raster_library);
        if (vr_library != VK_SUCCESS || !pre_raster_library) {
            impl.destroy_shader_module(impl.device, fragment_module_library, nullptr);
            impl.destroy_shader_module(impl.device, vertex_module_library, nullptr);
            impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
            return Status::Error(StatusCode::DeviceError,
                                 "the pre-rasterization pipeline library failed to compile");
        }

        // Library two: the fragment shader and the fragment output interface
        // (the fragment stage, the depth stencil, the colour blend and the
        // multisample state, with the rendering formats the output interface
        // needs).
        VkGraphicsPipelineLibraryCreateInfoEXT fragment_subset{};
        fragment_subset.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
        fragment_subset.flags = kGraphicsPipelineLibraryFragmentShaderBit |
                                kGraphicsPipelineLibraryFragmentOutputInterfaceBit;
        VkGraphicsPipelineCreateInfo fragment_library_info{};
        fragment_library_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        fragment_library_info.pNext = &fragment_subset;
        fragment_library_info.flags = kPipelineCreateLibraryBit;
        fragment_library_info.stageCount = 1;
        fragment_library_info.pStages = &library_stages[1];
        fragment_library_info.pMultisampleState = &multisample;
        fragment_library_info.pDepthStencilState = &depth_stencil;
        fragment_library_info.pColorBlendState = &color_blend;
        // The subset declaration is always attached; the rendering formats
        // join it when the device records into dynamic rendering.
        rendering_info.pNext = nullptr;
        fragment_subset.pNext = adapter_info_.supports_dynamic_rendering ? &rendering_info : nullptr;
        fragment_library_info.pNext = &fragment_subset;
        fragment_library_info.layout = pipeline_layout;
        VkPipeline fragment_library = nullptr;
        vr_library = impl.create_graphics_pipelines(impl.device, nullptr, 1, &fragment_library_info,
                                                    nullptr, &fragment_library);
        if (vr_library != VK_SUCCESS || !fragment_library) {
            impl.destroy_pipeline(impl.device, pre_raster_library, nullptr);
            impl.destroy_shader_module(impl.device, fragment_module_library, nullptr);
            impl.destroy_shader_module(impl.device, vertex_module_library, nullptr);
            impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
            return Status::Error(StatusCode::DeviceError,
                                 "the fragment pipeline library failed to compile");
        }

        // The link: both libraries in, link-time optimization on, no state of
        // its own (the four subsets are all carried by the libraries).
        void* libraries[2] = {pre_raster_library, fragment_library};
        VkPipelineLibraryCreateInfoKHR library_link{};
        library_link.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
        library_link.libraryCount = 2;
        library_link.pLibraries = libraries;
        VkGraphicsPipelineCreateInfo linked{};
        linked.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        linked.pNext = &library_link;
        linked.flags = kPipelineCreateLinkTimeOptimizationBit;
        linked.layout = pipeline_layout;
        VkPipeline linked_pipeline = nullptr;
        const VkResult vr_linked =
            impl.create_graphics_pipelines(impl.device, nullptr, 1, &linked, nullptr, &linked_pipeline);
        impl.destroy_pipeline(impl.device, fragment_library, nullptr);
        impl.destroy_pipeline(impl.device, pre_raster_library, nullptr);
        impl.destroy_shader_module(impl.device, fragment_module_library, nullptr);
        impl.destroy_shader_module(impl.device, vertex_module_library, nullptr);
        if (vr_linked != VK_SUCCESS || !linked_pipeline) {
            impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
            return Status::Error(StatusCode::DeviceError,
                                 "the pipeline libraries failed to link");
        }
        out.handle_ = linked_pipeline;
        out.layout_ = pipeline_layout;
        out.shader_module_ = nullptr;
        out.compute_ = false;
        out.owner_ = this;
        return Status::Ok();
    }

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    if (adapter_info_.supports_dynamic_rendering) {
        gpci.pNext = &rendering_info;
    }
    gpci.stageCount = stage_count;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vertex_input;
    gpci.pInputAssemblyState = &assembly;
    gpci.pViewportState = &viewport_state;
    gpci.pRasterizationState = &rasterization;
    gpci.pMultisampleState = &multisample;
    gpci.pDepthStencilState = &depth_stencil;
    gpci.pColorBlendState = &color_blend;
    gpci.pDynamicState = &dynamic_state;
    gpci.layout = pipeline_layout;
    gpci.renderPass = nullptr;
    gpci.subpass = 0;
    VkPipeline pipeline = nullptr;
    const VkResult vr =
        impl.create_graphics_pipelines(impl.device, nullptr, 1, &gpci, nullptr, &pipeline);
    if (fragment_module) {
        impl.destroy_shader_module(impl.device, fragment_module, nullptr);
    }
    impl.destroy_shader_module(impl.device, vertex_module, nullptr);
    if (vr != VK_SUCCESS || !pipeline) {
        impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateGraphicsPipelines failed");
    }
    out.handle_ = pipeline;
    out.layout_ = pipeline_layout;
    out.shader_module_ = nullptr;
    out.compute_ = false;
    out.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::CreateComputePipeline(const GraphicsPipelineDesc& desc,
                                            const DescriptorSetLayout& layout, Pipeline& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (desc.compute_spirv.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "the pipeline has no shader");
    }
    Impl& impl = *impl_;
    if (!impl.create_shader_module || !impl.create_compute_pipelines ||
        !impl.create_pipeline_layout) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan pipeline functions");
    }
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    const VkDescriptorSetLayout set_layout =
        static_cast<VkDescriptorSetLayout>(layout.NativeHandle());
    plci.pSetLayouts = &set_layout;
    VkPushConstantRange push_range{};
    if (desc.push_constant_bytes > 0) {
        push_range.stageFlags = gpu::vk::kShaderStageComputeBit;
        push_range.offset = 0;
        push_range.size = desc.push_constant_bytes;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &push_range;
    }
    VkPipelineLayout pipeline_layout = nullptr;
    if (impl.create_pipeline_layout(impl.device, &plci, nullptr, &pipeline_layout) != VK_SUCCESS ||
        !pipeline_layout) {
        return Status::Error(StatusCode::DeviceError, "vkCreatePipelineLayout failed");
    }
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = desc.compute_spirv.size() * sizeof(uint32_t);
    smci.pCode = desc.compute_spirv.data();
    VkShaderModule module = nullptr;
    if (impl.create_shader_module(impl.device, &smci, nullptr, &module) != VK_SUCCESS) {
        impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateShaderModule failed");
    }
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = gpu::vk::kShaderStageComputeBit;
    cpci.stage.module = module;
    cpci.stage.pName = "main";
    cpci.layout = pipeline_layout;
    VkPipeline pipeline = nullptr;
    const VkResult vr =
        impl.create_compute_pipelines(impl.device, nullptr, 1, &cpci, nullptr, &pipeline);
    impl.destroy_shader_module(impl.device, module, nullptr);
    if (vr != VK_SUCCESS || !pipeline) {
        impl.destroy_pipeline_layout(impl.device, pipeline_layout, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateComputePipelines failed");
    }
    out.handle_ = pipeline;
    out.layout_ = pipeline_layout;
    out.shader_module_ = nullptr;
    out.compute_ = true;
    out.owner_ = this;
    return Status::Ok();
}

// --- The command lists -------------------------------------------------------

VulkanBackend::CommandList::CommandList(CommandList&& other) noexcept
    : handle_(other.handle_), pool_(other.pool_), owner_(other.owner_) {
    other.handle_ = nullptr;
    other.pool_ = nullptr;
    other.owner_ = nullptr;
}

VulkanBackend::CommandList& VulkanBackend::CommandList::operator=(CommandList&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        pool_ = other.pool_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.pool_ = nullptr;
        other.owner_ = nullptr;
    }
    return *this;
}

VulkanBackend::CommandList::~CommandList() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.free_cmd_bufs && pool_ && handle_) {
        impl.free_cmd_bufs(impl.device, static_cast<VkCommandPool>(pool_), 1,
                           reinterpret_cast<const VkCommandBuffer*>(&handle_));
    }
    if (impl.device && impl.destroy_cmd_pool && pool_) {
        impl.destroy_cmd_pool(impl.device, static_cast<VkCommandPool>(pool_), nullptr);
    }
}

Status VulkanBackend::BeginCommandList(CommandList& list) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!impl.create_cmd_pool || !impl.alloc_cmd_bufs || !impl.begin_cmd_buf) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan command functions");
    }
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = impl.queue_family;
    VkCommandPool pool = nullptr;
    if (impl.create_cmd_pool(impl.device, &pci, nullptr, &pool) != VK_SUCCESS || !pool) {
        return Status::Error(StatusCode::DeviceError, "vkCreateCommandPool failed");
    }
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = nullptr;
    if (impl.alloc_cmd_bufs(impl.device, &ai, &cmd) != VK_SUCCESS || !cmd) {
        impl.destroy_cmd_pool(impl.device, pool, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkAllocateCommandBuffers failed");
    }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (impl.begin_cmd_buf(cmd, &bi) != VK_SUCCESS) {
        impl.free_cmd_bufs(impl.device, pool, 1, &cmd);
        impl.destroy_cmd_pool(impl.device, pool, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkBeginCommandBuffer failed");
    }
    list.handle_ = cmd;
    list.pool_ = pool;
    list.owner_ = this;
    return Status::Ok();
}

Status VulkanBackend::EndCommandList(CommandList& list) {
    Impl& impl = *impl_;
    if (!impl.end_cmd_buf || !list.handle_) {
        return Status::Error(StatusCode::DeviceError, "the command list was not begun");
    }
    const VkResult vr = impl.end_cmd_buf(static_cast<VkCommandBuffer>(list.handle_));
    return vr == VK_SUCCESS ? Status::Ok()
                            : Status::Error(StatusCode::DeviceError, "vkEndCommandBuffer failed");
}

Status VulkanBackend::SubmitAndWait(CommandList& list) {
    Impl& impl = *impl_;
    if ((!impl.queue_submit && !impl.queue_submit2) || !impl.wait_for_fences ||
        !impl.create_fence || !list.handle_) {
        return Status::Error(StatusCode::DeviceError, "the command list was not recorded");
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = nullptr;
    if (impl.create_fence(impl.device, &fci, nullptr, &fence) != VK_SUCCESS || !fence) {
        return Status::Error(StatusCode::DeviceError, "vkCreateFence failed");
    }
    const VkCommandBuffer cmd = static_cast<VkCommandBuffer>(list.handle_);
    VkResult vr = impl.SubmitCommandBuffer(cmd, fence);
    if (vr == VK_SUCCESS) {
        vr = impl.wait_for_fences(impl.device, 1, &fence, 1u, 5000000000ull);
    }
    impl.destroy_fence(impl.device, fence, nullptr);
    return vr == VK_SUCCESS ? Status::Ok()
                            : Status::Error(StatusCode::DeviceError, "the Vulkan submit failed");
}

Status VulkanBackend::SubmitWithTimeline(CommandList& list, uint64_t wait_value,
                                         uint64_t signal_value) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.timeline_semaphore_enabled || !impl.queue_timeline) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no timeline semaphore to submit with");
    }
    if (!impl.queue_submit2 || !list.handle_) {
        return Status::Error(StatusCode::DeviceError,
                             "timeline submit needs synchronization2 and a recorded list");
    }
    if (!gpu::vk::TimelineSubmitValid(impl.queue_timeline_value, wait_value, signal_value)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the timeline submit must advance the queue timeline");
    }
    VkCommandBufferSubmitInfo command{};
    command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    command.commandBuffer = static_cast<VkCommandBuffer>(list.handle_);
    VkSemaphoreSubmitInfo wait_info{};
    wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    wait_info.semaphore = impl.queue_timeline;
    wait_info.value = wait_value;
    wait_info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo signal_info{};
    signal_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signal_info.semaphore = impl.queue_timeline;
    signal_info.value = signal_value;
    signal_info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submit.waitSemaphoreInfoCount = wait_value != 0u ? 1u : 0u;
    submit.pWaitSemaphoreInfos = wait_value != 0u ? &wait_info : nullptr;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &command;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &signal_info;
    const VkResult vr = impl.queue_submit2(impl.queue, 1, &submit, nullptr);
    if (vr != VK_SUCCESS) {
        return Status::Error(StatusCode::DeviceError, "vkQueueSubmit2 failed");
    }
    impl.queue_timeline_value = signal_value;
    return Status::Ok();
}

Status VulkanBackend::SignalTimeline(uint64_t value) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.timeline_semaphore_enabled || !impl.queue_timeline ||
        !impl.signal_semaphore) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no timeline semaphore to signal");
    }
    if (!gpu::vk::TimelineSignalAdvances(impl.queue_timeline_value, value)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "a timeline signal must advance the semaphore");
    }
    VkSemaphoreSignalInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
    info.semaphore = impl.queue_timeline;
    info.value = value;
    const VkResult vr = impl.signal_semaphore(impl.device, &info);
    if (vr != VK_SUCCESS) {
        return Status::Error(StatusCode::DeviceError, "vkSignalSemaphore failed");
    }
    impl.queue_timeline_value = value;
    return Status::Ok();
}

Status VulkanBackend::WaitTimeline(uint64_t value, uint64_t timeout_ns) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.timeline_semaphore_enabled || !impl.queue_timeline ||
        !impl.wait_semaphores) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no timeline semaphore to wait on");
    }
    VkSemaphoreWaitInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    info.flags = 0;
    info.semaphoreCount = 1;
    info.pSemaphores = &impl.queue_timeline;
    info.pValues = &value;
    const VkResult vr = impl.wait_semaphores(impl.device, &info, timeout_ns);
    if (vr == VK_SUCCESS) {
        return Status::Ok();
    }
    if (vr == VK_TIMEOUT) {
        return Status::Error(StatusCode::DeviceError, "vkWaitSemaphores timed out");
    }
    return Status::Error(StatusCode::DeviceError, "vkWaitSemaphores failed");
}

Status VulkanBackend::ReadTimeline(uint64_t* out_value) {
    if (!out_value) {
        return Status::Error(StatusCode::InvalidArgument, "no value to write");
    }
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.timeline_semaphore_enabled || !impl.queue_timeline ||
        !impl.get_semaphore_counter_value) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no timeline semaphore to read");
    }
    uint64_t value = 0;
    const VkResult vr =
        impl.get_semaphore_counter_value(impl.device, impl.queue_timeline, &value);
    if (vr != VK_SUCCESS) {
        return Status::Error(StatusCode::DeviceError, "vkGetSemaphoreCounterValue failed");
    }
    *out_value = value;
    return Status::Ok();
}

VulkanBackend::MemoryStats VulkanBackend::GetMemoryStats() const noexcept {
    MemoryStats stats;
    if (!impl_) return stats;
    {
        std::lock_guard<std::mutex> heap_lock(impl_->heap_mutex);
        const gpu::vk::VulkanSlabHeapStats card = impl_->card_heap.Stats();
        const gpu::vk::VulkanSlabHeapStats rebar = impl_->rebar_heap.Stats();
        stats.slab_count = card.slab_count + rebar.slab_count;
        stats.slab_bytes = card.slab_bytes + rebar.slab_bytes;
        stats.used_bytes = card.used_bytes + rebar.used_bytes;
        stats.suballocated_allocations = impl_->suballocated_allocations;
        stats.direct_allocations = impl_->direct_allocations;
        stats.trimmed_slabs = impl_->trimmed_slabs;
        stats.trimmed_bytes = impl_->trimmed_bytes;
        stats.sparse_bound_bytes = impl_->sparse_bound_bytes;
        stats.slabs_enabled = impl_->SlabsEnabled();
    }
    stats.sparse_binding_enabled = adapter_info_.sparse_binding_enabled;
    return stats;
}

Status VulkanBackend::TrimMemory(uint64_t target_bytes) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!impl.free_mem) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan free function");
    }
    std::vector<void*> trimmed_handles;
    {
        std::lock_guard<std::mutex> heap_lock(impl.heap_mutex);
        auto apply = [&](gpu::vk::VulkanSlabHeap& heap, uint64_t heap_target) {
            const gpu::vk::VulkanSlabTrim trim = heap.Trim(heap_target);
            trimmed_handles.insert(trimmed_handles.end(), trim.handles.begin(),
                                   trim.handles.end());
            impl.trimmed_slabs += trim.slab_count;
            impl.trimmed_bytes += trim.bytes;
        };
        if (target_bytes == 0) {
            apply(impl.rebar_heap, 0);
            apply(impl.card_heap, 0);
        } else {
            const uint64_t total = impl.rebar_heap.Stats().slab_bytes +
                                   impl.card_heap.Stats().slab_bytes;
            if (total > target_bytes) {
                apply(impl.rebar_heap, target_bytes);
                const uint64_t rebar_now = impl.rebar_heap.Stats().slab_bytes;
                const uint64_t card_target =
                    target_bytes > rebar_now ? target_bytes - rebar_now : 0;
                apply(impl.card_heap, card_target);
            }
        }
    }
    // The trimmed slabs are already detached from both heaps, so the backend
    // memory objects can be released without holding the heap mutex.
    for (void* handle : trimmed_handles) {
        impl.free_mem(impl.device, static_cast<VkDeviceMemory>(handle), nullptr);
    }
    return Status::Ok();
}

VulkanBackend::SparseBuffer::SparseBuffer(SparseBuffer&& other) noexcept
    : handle_(other.handle_),
      owner_(other.owner_),
      size_(other.size_),
      page_size_(other.page_size_),
      memory_type_bits_(other.memory_type_bits_),
      arena_(std::move(other.arena_)),
      backing_memory_(std::move(other.backing_memory_)) {
    other.handle_ = nullptr;
    other.owner_ = nullptr;
    other.size_ = 0;
    other.page_size_ = 0;
    other.memory_type_bits_ = 0;
}

VulkanBackend::SparseBuffer& VulkanBackend::SparseBuffer::operator=(
    SparseBuffer&& other) noexcept {
    if (this != &other) {
        if (owner_ && owner_->impl_ && handle_) {
            Impl& impl = *owner_->impl_;
            if (impl.device && impl.destroy_buffer) {
                impl.destroy_buffer(impl.device, static_cast<VkBuffer>(handle_), nullptr);
            }
            if (impl.device && impl.free_mem) {
                for (void* memory : backing_memory_) {
                    impl.free_mem(impl.device, static_cast<VkDeviceMemory>(memory), nullptr);
                }
            }
        }
        handle_ = other.handle_;
        owner_ = other.owner_;
        size_ = other.size_;
        page_size_ = other.page_size_;
        memory_type_bits_ = other.memory_type_bits_;
        arena_ = std::move(other.arena_);
        backing_memory_ = std::move(other.backing_memory_);
        other.handle_ = nullptr;
        other.owner_ = nullptr;
        other.size_ = 0;
        other.page_size_ = 0;
        other.memory_type_bits_ = 0;
    }
    return *this;
}

VulkanBackend::SparseBuffer::~SparseBuffer() {
    if (!owner_ || !owner_->impl_ || !handle_) return;
    Impl& impl = *owner_->impl_;
    if (arena_ && !arena_->Bindings().empty() && impl.device &&
        impl.queue_bind_sparse && impl.sparse_queue && impl.create_fence &&
        impl.destroy_fence && impl.wait_for_fences) {
        std::vector<VkSparseMemoryBind> unbind_binds;
        unbind_binds.reserve(arena_->Bindings().size());
        for (const auto& entry : arena_->Bindings()) {
            VkSparseMemoryBind bind{};
            bind.resourceOffset = entry.second.resource_offset;
            bind.size = entry.second.size;
            bind.memory = nullptr;
            bind.memoryOffset = 0;
            bind.flags = 0;
            unbind_binds.push_back(bind);
        }
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = nullptr;
        if (impl.create_fence(impl.device, &fci, nullptr, &fence) == VK_SUCCESS && fence) {
            VkSparseBufferMemoryBindInfo buffer_bind{};
            buffer_bind.buffer = static_cast<VkBuffer>(handle_);
            buffer_bind.bindCount = static_cast<uint32_t>(unbind_binds.size());
            buffer_bind.pBinds = unbind_binds.data();
            VkBindSparseInfo info{};
            info.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO;
            info.bufferBindCount = 1;
            info.pBufferBinds = &buffer_bind;
            if (impl.queue_bind_sparse(impl.sparse_queue, 1, &info, fence) == VK_SUCCESS) {
                (void)impl.wait_for_fences(impl.device, 1, &fence, 1u, 5000000000ull);
            }
            impl.destroy_fence(impl.device, fence, nullptr);
        }
    }
    if (impl.device && impl.destroy_buffer) {
        impl.destroy_buffer(impl.device, static_cast<VkBuffer>(handle_), nullptr);
    }
    if (impl.device && impl.free_mem) {
        for (void* memory : backing_memory_) {
            impl.free_mem(impl.device, static_cast<VkDeviceMemory>(memory), nullptr);
        }
    }
    const uint64_t bound = arena_ ? arena_->BoundBytes() : 0;
    impl.sparse_bound_bytes = impl.sparse_bound_bytes > bound
                                  ? impl.sparse_bound_bytes - bound
                                  : 0;
}

uint64_t VulkanBackend::SparseBuffer::BoundBytes() const noexcept {
    return arena_ ? arena_->BoundBytes() : 0;
}

uint64_t VulkanBackend::SparseBuffer::HoleBytes() const noexcept {
    return arena_ ? arena_->HoleBytes() : 0;
}

Status VulkanBackend::CreateSparseBuffer(const SparseBufferDesc& desc, SparseBuffer& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.sparse_binding_enabled || !impl.queue_bind_sparse ||
        !impl.sparse_queue) {
        return Status::Error(StatusCode::DeviceError,
                             "the device has no sparse binding queue");
    }
    if (desc.size == 0 || desc.size % desc.page_size != 0 ||
        !gpu::vk::IsValidVulkanSparsePageSize(desc.page_size)) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the sparse buffer size or page size is not valid");
    }
    if (!impl.create_buffer || !impl.destroy_buffer || !impl.get_buf_mem_reqs ||
        !impl.alloc_mem || !impl.free_mem || !impl.create_fence ||
        !impl.destroy_fence || !impl.wait_for_fences) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan sparse buffer functions");
    }
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
    if (adapter_info_.supports_sparse_residency) {
        bci.flags |= VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    }
    bci.size = desc.size;
    bci.usage = desc.usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const uint32_t families[2] = {impl.queue_family, impl.sparse_queue_family};
    if (impl.sparse_queue_family != impl.queue_family) {
        bci.sharingMode = VK_SHARING_MODE_CONCURRENT;
        bci.queueFamilyIndexCount = 2;
        bci.pQueueFamilyIndices = families;
    } else {
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    VkBuffer buffer = nullptr;
    if (impl.create_buffer(impl.device, &bci, nullptr, &buffer) != VK_SUCCESS || !buffer) {
        return Status::Error(StatusCode::DeviceError, "vkCreateBuffer failed");
    }
    VkMemoryRequirements reqs{};
    impl.get_buf_mem_reqs(impl.device, buffer, &reqs);
    out.handle_ = buffer;
    out.owner_ = this;
    out.size_ = desc.size;
    out.page_size_ = desc.page_size;
    out.memory_type_bits_ = reqs.memoryTypeBits;
    out.arena_ = std::make_shared<gpu::vk::VulkanSparseVirtualArena>(desc.size, desc.page_size);
    out.backing_memory_.clear();
    return Status::Ok();
}

Status VulkanBackend::BindSparseRange(SparseBuffer& buffer, uint64_t offset, uint64_t size) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.sparse_binding_enabled || !impl.queue_bind_sparse ||
        !impl.sparse_queue || buffer.owner_ != this || !buffer.handle_ || !buffer.arena_) {
        return Status::Error(StatusCode::DeviceError, "the sparse buffer is not usable");
    }
    if (size == 0 || offset % buffer.page_size_ != 0 || size % buffer.page_size_ != 0 ||
        offset > buffer.size_ || size > buffer.size_ - offset) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the sparse bind range is not page aligned or in range");
    }
    const int32_t mtype = FindMemoryType(impl.physical_device, impl.get_mem_props,
                                         buffer.memory_type_bits_, 0u,
                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mtype < 0) {
        return Status::Error(StatusCode::DeviceError, "no device local sparse memory type");
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = size;
    mai.memoryTypeIndex = static_cast<uint32_t>(mtype);
    VkDeviceMemory memory = nullptr;
    if (impl.alloc_mem(impl.device, &mai, nullptr, &memory) != VK_SUCCESS || !memory) {
        return Status::Error(StatusCode::DeviceError, "vkAllocateMemory failed for sparse bind");
    }
    const uint64_t memory_id = reinterpret_cast<uint64_t>(memory);
    if (!buffer.arena_->Bind(offset, size, memory_id, 0)) {
        impl.free_mem(impl.device, memory, nullptr);
        return Status::Error(StatusCode::DeviceError, "the sparse range overlaps or is misaligned");
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = nullptr;
    if (impl.create_fence(impl.device, &fci, nullptr, &fence) != VK_SUCCESS || !fence) {
        buffer.arena_->Unbind(offset, size);
        impl.free_mem(impl.device, memory, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateFence failed");
    }
    VkSparseMemoryBind sparse_bind{};
    sparse_bind.resourceOffset = offset;
    sparse_bind.size = size;
    sparse_bind.memory = memory;
    sparse_bind.memoryOffset = 0;
    sparse_bind.flags = 0;
    VkSparseBufferMemoryBindInfo buffer_bind{};
    buffer_bind.buffer = static_cast<VkBuffer>(buffer.handle_);
    buffer_bind.bindCount = 1;
    buffer_bind.pBinds = &sparse_bind;
    VkBindSparseInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO;
    info.bufferBindCount = 1;
    info.pBufferBinds = &buffer_bind;
    VkResult vr = impl.queue_bind_sparse(impl.sparse_queue, 1, &info, fence);
    if (vr == VK_SUCCESS) {
        vr = impl.wait_for_fences(impl.device, 1, &fence, 1u, 5000000000ull);
    }
    impl.destroy_fence(impl.device, fence, nullptr);
    if (vr != VK_SUCCESS) {
        buffer.arena_->Unbind(offset, size);
        impl.free_mem(impl.device, memory, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkQueueBindSparse bind failed");
    }
    buffer.backing_memory_.push_back(memory);
    impl.sparse_bound_bytes += size;
    return Status::Ok();
}

Status VulkanBackend::UnbindSparseRange(SparseBuffer& buffer, uint64_t offset, uint64_t size) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    Impl& impl = *impl_;
    if (!adapter_info_.sparse_binding_enabled || !impl.queue_bind_sparse ||
        !impl.sparse_queue || buffer.owner_ != this || !buffer.handle_ || !buffer.arena_) {
        return Status::Error(StatusCode::DeviceError, "the sparse buffer is not usable");
    }
    std::vector<gpu::vk::VulkanSparseBinding> removed;
    if (!buffer.arena_->Unbind(offset, size, &removed) || removed.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "the sparse range is not bound");
    }
    std::vector<VkSparseMemoryBind> binds;
    binds.reserve(removed.size());
    for (const gpu::vk::VulkanSparseBinding& cut : removed) {
        VkSparseMemoryBind bind{};
        bind.resourceOffset = cut.resource_offset;
        bind.size = cut.size;
        bind.memory = nullptr;
        bind.memoryOffset = 0;
        bind.flags = 0;
        binds.push_back(bind);
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = nullptr;
    if (impl.create_fence(impl.device, &fci, nullptr, &fence) != VK_SUCCESS || !fence) {
        return Status::Error(StatusCode::DeviceError, "vkCreateFence failed");
    }
    VkSparseBufferMemoryBindInfo buffer_bind{};
    buffer_bind.buffer = static_cast<VkBuffer>(buffer.handle_);
    buffer_bind.bindCount = static_cast<uint32_t>(binds.size());
    buffer_bind.pBinds = binds.data();
    VkBindSparseInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO;
    info.bufferBindCount = 1;
    info.pBufferBinds = &buffer_bind;
    VkResult vr = impl.queue_bind_sparse(impl.sparse_queue, 1, &info, fence);
    if (vr == VK_SUCCESS) {
        vr = impl.wait_for_fences(impl.device, 1, &fence, 1u, 5000000000ull);
    }
    impl.destroy_fence(impl.device, fence, nullptr);
    if (vr != VK_SUCCESS) {
        return Status::Error(StatusCode::DeviceError, "vkQueueBindSparse unbind failed");
    }
    for (const gpu::vk::VulkanSparseBinding& cut : removed) {
        if (impl.sparse_bound_bytes >= cut.size) impl.sparse_bound_bytes -= cut.size;
    }
    for (auto it = buffer.backing_memory_.begin(); it != buffer.backing_memory_.end();) {
        bool referenced = false;
        const uint64_t id = reinterpret_cast<uint64_t>(*it);
        for (const auto& entry : buffer.arena_->Bindings()) {
            if (entry.second.memory_id == id) {
                referenced = true;
                break;
            }
        }
        if (!referenced) {
            impl.free_mem(impl.device, static_cast<VkDeviceMemory>(*it), nullptr);
            it = buffer.backing_memory_.erase(it);
        } else {
            ++it;
        }
    }
    return Status::Ok();
}

void VulkanBackend::CmdTransitionBuffer(CommandList& list, const Buffer& buffer,
                                        gpu::vk::ResourceState before,
                                        gpu::vk::ResourceState after) {
    Impl& impl = *impl_;
    if ((!impl.cmd_pipeline_barrier && !impl.cmd_pipeline_barrier2) || !list.handle_ ||
        !buffer.NativeHandle()) {
        return;
    }
    const gpu::vk::Barrier barrier = gpu::vk::TranslateTransition(before, after, false, false);
    impl.RecordBufferBarrier(static_cast<VkCommandBuffer>(list.handle_),
                             static_cast<VkBuffer>(buffer.NativeHandle()), barrier.src_stage,
                             barrier.src_access, barrier.dst_stage, barrier.dst_access);
}

void VulkanBackend::CmdBarrierBuffer(CommandList& list, const Buffer& buffer, uint32_t src_stage,
                                    uint32_t src_access, uint32_t dst_stage, uint32_t dst_access) {
    Impl& impl = *impl_;
    if ((!impl.cmd_pipeline_barrier && !impl.cmd_pipeline_barrier2) || !list.handle_ ||
        !buffer.NativeHandle()) {
        return;
    }
    impl.RecordBufferBarrier(static_cast<VkCommandBuffer>(list.handle_),
                             static_cast<VkBuffer>(buffer.NativeHandle()), src_stage, src_access,
                             dst_stage, dst_access);
}

void VulkanBackend::CmdBarrierImage(CommandList& list, const Image& image, uint32_t src_stage,
                                    uint32_t src_access, uint32_t dst_stage, uint32_t dst_access,
                                    uint32_t old_layout, uint32_t new_layout) {
    Impl& impl = *impl_;
    if ((!impl.cmd_pipeline_barrier && !impl.cmd_pipeline_barrier2) || !list.handle_ ||
        !image.NativeHandle()) {
        return;
    }
    const bool depth_stencil =
        IsDepthFormat(image.Format()) ||
        old_layout == gpu::vk::kImageLayoutDepthStencilAttachmentOptimal ||
        new_layout == gpu::vk::kImageLayoutDepthStencilAttachmentOptimal;
    impl.RecordImageBarrier(static_cast<VkCommandBuffer>(list.handle_),
                            static_cast<VkImage>(image.NativeHandle()),
                            AspectMaskForFormat(image.Format(), depth_stencil), old_layout,
                            new_layout, src_stage, src_access, dst_stage, dst_access);
}

void VulkanBackend::CmdBarrierMemory(CommandList& list, uint32_t src_stage, uint32_t src_access,
                                     uint32_t dst_stage, uint32_t dst_access) {
    Impl& impl = *impl_;
    if ((!impl.cmd_pipeline_barrier && !impl.cmd_pipeline_barrier2) || !list.handle_) {
        return;
    }
    impl.RecordMemoryBarrier(static_cast<VkCommandBuffer>(list.handle_), src_stage, src_access,
                             dst_stage, dst_access);
}

namespace {

// The replay state of a translated frame that survives a chunk boundary: the
// render-pass split in PresentTranslatedFrame records the same commands in
// several ranges, and the bound pipeline, index buffer and descriptor buffer
// are command-buffer state that must carry across them.
struct TranslatedRecordState {
    const VulkanBackend::Pipeline* bound = nullptr;
    bool index_bound = false;
    const VulkanBackend::DescriptorBuffer* descriptor_buffer = nullptr;
};

Status RecordTranslatedCommandRange(VulkanBackend& backend,
                                    VulkanBackend::CommandList& list,
                                    const gpu::bridge::Translation& translation,
                                    const VulkanBackend::FrameObjects& objects,
                                    size_t begin_command, size_t end_command,
                                    TranslatedRecordState& state) {
    const auto find_pipeline = [&objects](uint32_t id, bool want_compute,
                                          bool want_graphics) -> const VulkanBackend::Pipeline* {
        const VulkanBackend::Pipeline* fallback = nullptr;
        for (const auto& entry : objects.pipelines) {
            if (entry.first != id || entry.second == nullptr) continue;
            if (fallback == nullptr) fallback = entry.second;
            if (want_compute && entry.second->IsCompute()) return entry.second;
            if (want_graphics && !entry.second->IsCompute()) return entry.second;
        }
        return fallback;
    };
    const auto find_buffer = [&objects](uint32_t id) -> const VulkanBackend::Buffer* {
        for (const auto& entry : objects.buffers) {
            if (entry.first == id) return entry.second;
        }
        return nullptr;
    };
    const auto find_image = [&objects](uint32_t id) -> const VulkanBackend::Image* {
        for (const auto& entry : objects.images) {
            if (entry.first == id) return entry.second;
        }
        for (const auto& entry : objects.textures) {
            if (entry.first == id) return entry.second;
        }
        return nullptr;
    };

    for (size_t command_index = begin_command; command_index < end_command; ++command_index) {
        const gpu::bridge::Command& command = translation.commands[command_index];
        switch (command.op) {
            case gpu::bridge::Op::kBindPipeline: {
                const bool want_compute =
                    gpu::vk::TranslatedBindTargetsCompute(command.stage_mask);
                const bool want_graphics =
                    gpu::vk::TranslatedBindTargetsGraphics(command.stage_mask);
                state.bound =
                    find_pipeline(command.pipeline, want_compute, want_graphics);
                if (state.bound == nullptr) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "the frame binds a pipeline it does not carry");
                }
                backend.CmdBindPipeline(list, *state.bound);
                break;
            }
            case gpu::bridge::Op::kBindDescriptorSet: {
                if (state.bound == nullptr) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "the frame binds a table with no pipeline bound");
                }
                gpu::vk::DescriptorBindReplayCaps caps;
                caps.descriptor_buffer_enabled = backend.SupportsDescriptorBuffers();
                caps.push_descriptor_enabled = backend.SupportsPushDescriptors();
                caps.descriptor_buffer_carried = objects.descriptor_buffer != nullptr;
                caps.push_write_slots =
                    static_cast<uint32_t>(objects.push_descriptor_writes.size());
                caps.descriptor_set_carried =
                    objects.set != nullptr && objects.layout != nullptr;
                const gpu::vk::DescriptorBindReplayPlan plan =
                    gpu::vk::PlanDescriptorBindReplay(command, caps,
                                                      objects.descriptor_buffer_offset);
                if (plan.valid && plan.route == gpu::vk::DescriptorBindRoute::kDescriptorBuffer) {
                    if (state.descriptor_buffer != objects.descriptor_buffer) {
                        backend.CmdBindDescriptorBuffers(list, *objects.descriptor_buffer);
                        state.descriptor_buffer = objects.descriptor_buffer;
                    }
                    backend.CmdSetDescriptorBufferOffsets(list, *state.bound, plan.set, 0u,
                                                          plan.buffer_offset);
                    break;
                }
                if (plan.valid && plan.route == gpu::vk::DescriptorBindRoute::kPushDescriptor) {
                    std::vector<VulkanBackend::PushDescriptorWrite> writes;
                    writes.reserve(plan.push_write_count);
                    for (uint32_t slot = 0; slot < plan.descriptor_count; ++slot) {
                        const size_t source_index =
                            static_cast<size_t>(plan.descriptor_base) + slot;
                        VulkanBackend::PushDescriptorWrite write =
                            objects.push_descriptor_writes[source_index];
                        write.binding = plan.first_binding;
                        write.array_element = plan.descriptor_base + slot;
                        write.descriptor_type = plan.descriptor_type;
                        writes.push_back(write);
                    }
                    backend.CmdPushDescriptorSet(list, *state.bound, plan.set, writes);
                    break;
                }
                if (objects.set == nullptr || objects.layout == nullptr) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "the frame binds a table with no set or layout");
                }
                backend.CmdBindDescriptorSets(list, *state.bound, *objects.layout,
                                              *objects.set, command.set);
                break;
            }
            case gpu::bridge::Op::kPushConstants: {
                if (state.bound == nullptr) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "the frame sets constants with no pipeline bound");
                }
                backend.CmdPushConstants(
                    list, *state.bound, command.stage_mask, command.constant_offset,
                    command.constants.empty() ? nullptr : command.constants.data(),
                    static_cast<uint32_t>(command.constants.size()));
                break;
            }
            case gpu::bridge::Op::kPipelineBarrier: {
                if (command.image) {
                    const VulkanBackend::Image* image = find_image(command.resource);
                    if (image != nullptr) {
                        backend.CmdBarrierImage(list, *image, command.src_stage,
                                                command.src_access, command.dst_stage,
                                                command.dst_access, command.old_layout,
                                                command.new_layout);
                        break;
                    }
                    // The frame did not hand over the texture object. Order the
                    // two sides of the barrier with a global memory barrier
                    // rather than refusing the whole frame; a caller that
                    // carries the texture gets the image barrier above.
                    backend.CmdBarrierMemory(list, command.src_stage, command.src_access,
                                             command.dst_stage, command.dst_access);
                    break;
                }
                const VulkanBackend::Buffer* buffer = find_buffer(command.resource);
                if (buffer == nullptr) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "the frame barriers a buffer it does not carry");
                }
                backend.CmdBarrierBuffer(list, *buffer, command.src_stage, command.src_access,
                                         command.dst_stage, command.dst_access);
                break;
            }
            case gpu::bridge::Op::kDrawIndexed:
                // The console's indexed draw reads the index buffer the title
                // bound before it; a frame recorded from nothing names it here.
                if (!state.index_bound) {
                    backend.CmdBindIndexBuffer(list, *objects.index_buffer,
                                               objects.index_offset, objects.index_32bit);
                    state.index_bound = true;
                }
                backend.CmdDrawIndexed(list, command.index_count, command.instance_count,
                                       command.first_index, command.base_vertex,
                                       command.first_instance);
                break;
            case gpu::bridge::Op::kDispatch:
                backend.CmdDispatch(list, command.groups[0], command.groups[1],
                                    command.groups[2]);
                break;
            case gpu::bridge::Op::kDispatchIndirect: {
                const VulkanBackend::Buffer* arguments = find_buffer(command.resource);
                if (arguments == nullptr) {
                    return Status::Error(
                        StatusCode::InvalidArgument,
                        "the frame dispatches indirectly from a buffer it does not carry");
                }
                backend.CmdDispatchIndirect(list, *arguments, command.offset);
                break;
            }
            case gpu::bridge::Op::kDrawIndirect: {
                const VulkanBackend::Buffer* arguments = find_buffer(command.resource);
                if (arguments == nullptr) {
                    return Status::Error(
                        StatusCode::InvalidArgument,
                        "the frame draws indirectly from a buffer it does not carry");
                }
                backend.CmdDrawIndirect(list, *arguments, command.offset, command.draw_count,
                                        command.stride);
                break;
            }
            case gpu::bridge::Op::kDrawIndexedIndirect: {
                const VulkanBackend::Buffer* arguments = find_buffer(command.resource);
                if (arguments == nullptr) {
                    return Status::Error(
                        StatusCode::InvalidArgument,
                        "the frame draws indirectly from a buffer it does not carry");
                }
                if (!state.index_bound) {
                    backend.CmdBindIndexBuffer(list, *objects.index_buffer,
                                               objects.index_offset, objects.index_32bit);
                    state.index_bound = true;
                }
                backend.CmdDrawIndexedIndirect(list, *arguments, command.offset,
                                               command.draw_count, command.stride);
                break;
            }
            case gpu::bridge::Op::kDrawMeshTasks:
                // Stage F60: the mesh dispatch records when the device took
                // VK_EXT_mesh_shader; the refusal stays a whole-frame one
                // where it does not, so a title sees the gap by name.
                if (!backend.SupportsMeshShaders()) {
                    return Status::Error(
                        StatusCode::DeviceError,
                        "mesh tasks need VK_EXT_mesh_shader, which this device does not enable");
                }
                backend.CmdDrawMeshTasks(list, command.groups[0], command.groups[1],
                                         command.groups[2]);
                break;
            case gpu::bridge::Op::kCopyBuffer: {
                const VulkanBackend::Buffer* source = find_buffer(command.resource);
                const VulkanBackend::Buffer* destination =
                    find_buffer(command.resource_destination);
                if (source == nullptr || destination == nullptr) {
                    return Status::Error(StatusCode::InvalidArgument,
                                         "the frame copies a buffer it does not carry");
                }
                backend.CmdCopyBuffer(list, *source, *destination, command.offset,
                                      command.destination_offset, command.size);
                break;
            }
        }
    }
    return Status::Ok();
}

}  // namespace

Status VulkanBackend::RecordTranslatedFrame(CommandList& list,
                                            const gpu::bridge::Translation& translation,
                                            const FrameObjects& objects) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (!list.handle_) {
        return Status::Error(StatusCode::InvalidArgument, "the command list was not begun");
    }
    if (!translation.complete) {
        std::string note = "the frame names " +
                           std::to_string(translation.unsupported.size()) +
                           " commands this device cannot record";
        if (!translation.unsupported.empty()) note += ": " + translation.unsupported.front();
        return Status::Error(StatusCode::DeviceError, note);
    }
    TranslatedRecordState state;
    state.index_bound = objects.index_buffer == nullptr;
    return RecordTranslatedCommandRange(*this, list, translation, objects, 0u,
                                        translation.commands.size(), state);
}

namespace {

// A render target's writes are ordered against the colour attachment stage.
// The console's resource states do not name that stage (its Render Target
// state is not part of the shared translation table), so the layouts the
// barrier moves between decide it here.
void RefineColorAttachmentBarrier(uint32_t old_layout, uint32_t new_layout,
                                  gpu::vk::Barrier& barrier) {
    constexpr uint32_t kColorAttachmentWrite = 0x00000100u;
    constexpr uint32_t kColorAttachmentRead = 0x00000080u;
    // A console resource in COMMON is carried as the general layout, which can
    // hold a render target's writes too; order those against the attachment
    // output stage just as the dedicated colour attachment layout is.
    const bool new_color = new_layout == gpu::vk::kImageLayoutColorAttachmentOptimal ||
                           new_layout == gpu::vk::kImageLayoutGeneral;
    const bool old_color = old_layout == gpu::vk::kImageLayoutColorAttachmentOptimal ||
                           old_layout == gpu::vk::kImageLayoutGeneral;
    if (new_color) {
        barrier.dst_stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.dst_access |= kColorAttachmentWrite;
    }
    if (old_color) {
        barrier.src_stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.src_access |= kColorAttachmentWrite | kColorAttachmentRead;
    }
}

}  // namespace

void VulkanBackend::CmdTransitionImage(CommandList& list, const Image& image,
                                       gpu::vk::ResourceState before,
                                       gpu::vk::ResourceState after, bool depth) {
    CmdTransitionImageLayout(list, image, before, after, depth, false);
}

void VulkanBackend::CmdTransitionImageLayout(CommandList& list, const Image& image,
                                             gpu::vk::ResourceState before,
                                             gpu::vk::ResourceState after, bool depth,
                                             bool discard_contents) {
    Impl& impl = *impl_;
    if ((!impl.cmd_pipeline_barrier && !impl.cmd_pipeline_barrier2) || !list.handle_ ||
        !image.NativeHandle()) {
        return;
    }
    gpu::vk::Barrier barrier = gpu::vk::TranslateTransition(before, after, depth, true);
    // A texture's first use discards whatever its memory held, so the barrier
    // starts from the undefined layout in that case.
    if (discard_contents) {
        barrier.old_layout = gpu::vk::kImageLayoutUndefined;
    }
    RefineColorAttachmentBarrier(barrier.old_layout, barrier.new_layout, barrier);
    impl.RecordImageBarrier(static_cast<VkCommandBuffer>(list.handle_),
                            static_cast<VkImage>(image.NativeHandle()),
                            AspectMaskForFormat(image.Format(), depth), barrier.old_layout,
                            barrier.new_layout, barrier.src_stage, barrier.src_access,
                            barrier.dst_stage, barrier.dst_access);
}

void VulkanBackend::CmdTransitionSwapchainImage(CommandList& list, const Swapchain& chain,
                                                uint32_t index,
                                                gpu::vk::ResourceState before,
                                                gpu::vk::ResourceState after,
                                                bool discard_contents) {
    Impl& impl = *impl_;
    if ((!impl.cmd_pipeline_barrier && !impl.cmd_pipeline_barrier2) || !list.handle_ ||
        index >= chain.images_.size()) {
        return;
    }
    const VkImage image = static_cast<VkImage>(chain.images_[index]);
    if (!image) {
        return;
    }
    gpu::vk::Barrier barrier = gpu::vk::TranslateTransition(before, after, false, true);
    if (discard_contents) {
        barrier.old_layout = gpu::vk::kImageLayoutUndefined;
    }
    RefineColorAttachmentBarrier(barrier.old_layout, barrier.new_layout, barrier);
    impl.RecordImageBarrier(static_cast<VkCommandBuffer>(list.handle_), image,
                            VK_IMAGE_ASPECT_COLOR_BIT, barrier.old_layout, barrier.new_layout,
                            barrier.src_stage, barrier.src_access, barrier.dst_stage,
                            barrier.dst_access);
}

void VulkanBackend::CmdCopyImageToBuffer(CommandList& list, const Image& image,
                                         const Buffer& destination,
                                         gpu::vk::ResourceState state) {
    Impl& impl = *impl_;
    if (!impl.cmd_copy_image_to_buffer || !list.handle_ || !image.NativeHandle() ||
        !destination.NativeHandle()) {
        return;
    }
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    // A row length and an image height of zero mean the texels are written
    // tightly packed, one row after the other.
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = VkOffset3D{0, 0, 0};
    region.imageExtent = VkExtent3D{image.Width(), image.Height(), 1};
    impl.cmd_copy_image_to_buffer(static_cast<VkCommandBuffer>(list.handle_),
                                  static_cast<VkImage>(image.NativeHandle()),
                                  gpu::vk::TranslateImageLayout(state, false),
                                  static_cast<VkBuffer>(destination.NativeHandle()), 1u,
                                  &region);
}

void VulkanBackend::CmdCopySwapchainImageToBuffer(CommandList& list, const Swapchain& chain,
                                                  uint32_t index, const Buffer& destination,
                                                  gpu::vk::ResourceState state) {
    Impl& impl = *impl_;
    if (!impl.cmd_copy_image_to_buffer || !list.handle_ || index >= chain.images_.size() ||
        !destination.NativeHandle()) {
        return;
    }
    const VkImage image = static_cast<VkImage>(chain.images_[index]);
    if (!image) {
        return;
    }
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    // Zero means tightly packed: one row after the other, no padding.
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = VkOffset3D{0, 0, 0};
    region.imageExtent = VkExtent3D{chain.Width(), chain.Height(), 1};
    impl.cmd_copy_image_to_buffer(static_cast<VkCommandBuffer>(list.handle_), image,
                                  gpu::vk::TranslateImageLayout(state, false),
                                  static_cast<VkBuffer>(destination.NativeHandle()), 1u, &region);
}

void VulkanBackend::CmdBindPipeline(CommandList& list, const Pipeline& pipeline) {
    Impl& impl = *impl_;
    if (!impl.cmd_bind_pipeline || !list.handle_ || !pipeline.NativeHandle()) {
        return;
    }
    // VkPipelineBindPoint: 0 = GRAPHICS, 1 = COMPUTE.
    const uint32_t bind_point = pipeline.IsCompute() ? 1u : 0u;
    impl.cmd_bind_pipeline(static_cast<VkCommandBuffer>(list.handle_), bind_point,
                           static_cast<VkPipeline>(pipeline.NativeHandle()));
}

void VulkanBackend::CmdBindDescriptorSets(CommandList& list, const Pipeline& pipeline,
                                          const DescriptorSetLayout& layout,
                                          const DescriptorSet& set, uint32_t first_set) {
    Impl& impl = *impl_;
    if (!impl.cmd_bind_descriptor_sets || !list.handle_ || !pipeline.NativeLayout() ||
        !set.NativeHandle()) {
        return;
    }
    (void)layout;
    const uint32_t bind_point = pipeline.IsCompute() ? 1u : 0u;
    const VkDescriptorSet sets[1] = {static_cast<VkDescriptorSet>(set.NativeHandle())};
    impl.cmd_bind_descriptor_sets(static_cast<VkCommandBuffer>(list.handle_), bind_point,
                                  static_cast<VkPipelineLayout>(pipeline.NativeLayout()),
                                  first_set, 1u, sets, 0u, nullptr);
}

void VulkanBackend::CmdSetViewport(CommandList& list, float x, float y, float width, float height,
                                   float min_depth, float max_depth) {
    Impl& impl = *impl_;
    if (!impl.cmd_set_viewport || !list.handle_) {
        return;
    }
    VkViewport viewport{};
    viewport.x = x;
    viewport.y = y;
    viewport.width = width;
    viewport.height = height;
    viewport.minDepth = min_depth;
    viewport.maxDepth = max_depth;
    impl.cmd_set_viewport(static_cast<VkCommandBuffer>(list.handle_), 0, 1, &viewport);
}

void VulkanBackend::CmdSetScissor(CommandList& list, uint32_t x, uint32_t y, uint32_t width,
                                  uint32_t height) {
    Impl& impl = *impl_;
    if (!impl.cmd_set_scissor || !list.handle_) {
        return;
    }
    VkRect2D scissor{};
    scissor.x = static_cast<int32_t>(x);
    scissor.y = static_cast<int32_t>(y);
    scissor.width = width;
    scissor.height = height;
    impl.cmd_set_scissor(static_cast<VkCommandBuffer>(list.handle_), 0, 1, &scissor);
}

void VulkanBackend::CmdBindVertexBuffers(CommandList& list, uint32_t binding,
                                         const Buffer& buffer, uint64_t offset) {
    Impl& impl = *impl_;
    if (!impl.cmd_bind_vertex_buffers || !list.handle_ || !buffer.NativeHandle()) {
        return;
    }
    const VkBuffer buffers[1] = {static_cast<VkBuffer>(buffer.NativeHandle())};
    const VkDeviceSize offsets[1] = {offset};
    impl.cmd_bind_vertex_buffers(static_cast<VkCommandBuffer>(list.handle_), binding, 1, buffers,
                                 offsets);
}

void VulkanBackend::CmdBindIndexBuffer(CommandList& list, const Buffer& buffer, uint64_t offset,
                                       bool is_32bit) {
    Impl& impl = *impl_;
    if (!impl.cmd_bind_index_buffer || !list.handle_ || !buffer.NativeHandle()) {
        return;
    }
    impl.cmd_bind_index_buffer(static_cast<VkCommandBuffer>(list.handle_),
                               static_cast<VkBuffer>(buffer.NativeHandle()), offset,
                               is_32bit ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
}

void VulkanBackend::CmdDraw(CommandList& list, uint32_t vertex_count, uint32_t instance_count,
                            uint32_t first_vertex, uint32_t first_instance) {
    Impl& impl = *impl_;
    if (!impl.cmd_draw || !list.handle_) {
        return;
    }
    impl.cmd_draw(static_cast<VkCommandBuffer>(list.handle_), vertex_count, instance_count,
                  first_vertex, first_instance);
}

void VulkanBackend::CmdDrawIndexed(CommandList& list, uint32_t index_count,
                                   uint32_t instance_count, uint32_t first_index,
                                   int32_t vertex_offset, uint32_t first_instance) {
    Impl& impl = *impl_;
    if (!impl.cmd_draw_indexed || !list.handle_) {
        return;
    }
    impl.cmd_draw_indexed(static_cast<VkCommandBuffer>(list.handle_), index_count,
                          instance_count, first_index, vertex_offset, first_instance);
}

void VulkanBackend::CmdDispatch(CommandList& list, uint32_t groups_x, uint32_t groups_y,
                                uint32_t groups_z) {
    Impl& impl = *impl_;
    if (!impl.cmd_dispatch || !list.handle_) {
        return;
    }
    impl.cmd_dispatch(static_cast<VkCommandBuffer>(list.handle_), groups_x, groups_y, groups_z);
}

// Stage F60: the mesh dispatch (vkCmdDrawMeshTasksEXT). A silent no-op on a
// host without the extension, the same contract the other Cmd* entries keep:
// the frame-level path refuses instead, so a title sees the gap by name.
void VulkanBackend::CmdDrawMeshTasks(CommandList& list, uint32_t groups_x, uint32_t groups_y,
                                     uint32_t groups_z) {
    Impl& impl = *impl_;
    if (!impl.cmd_draw_mesh_tasks || !list.handle_) {
        return;
    }
    impl.cmd_draw_mesh_tasks(static_cast<VkCommandBuffer>(list.handle_), groups_x, groups_y,
                             groups_z);
}

void VulkanBackend::CmdPushConstants(CommandList& list, const Pipeline& pipeline,
                                    uint32_t stage_mask, uint32_t offset,
                                    const void* data, uint32_t size) {
    Impl& impl = *impl_;
    if (!impl.cmd_push_constants || !list.handle_ || !pipeline.NativeLayout() ||
        data == nullptr || size == 0) {
        return;
    }
    impl.cmd_push_constants(static_cast<VkCommandBuffer>(list.handle_),
                            static_cast<VkPipelineLayout>(pipeline.NativeLayout()), stage_mask,
                            offset, size, data);
}

void VulkanBackend::CmdDispatchIndirect(CommandList& list, const Buffer& arguments,
                                       uint64_t offset) {
    Impl& impl = *impl_;
    if (!impl.cmd_dispatch_indirect || !list.handle_ || !arguments.NativeHandle()) {
        return;
    }
    impl.cmd_dispatch_indirect(static_cast<VkCommandBuffer>(list.handle_),
                               static_cast<VkBuffer>(arguments.NativeHandle()), offset);
}

void VulkanBackend::CmdDrawIndirect(CommandList& list, const Buffer& arguments, uint64_t offset,
                                   uint32_t draw_count, uint32_t stride) {
    Impl& impl = *impl_;
    if (!impl.cmd_draw_indirect || !list.handle_ || !arguments.NativeHandle()) {
        return;
    }
    impl.cmd_draw_indirect(static_cast<VkCommandBuffer>(list.handle_),
                           static_cast<VkBuffer>(arguments.NativeHandle()), offset, draw_count,
                           stride);
}

void VulkanBackend::CmdDrawIndexedIndirect(CommandList& list, const Buffer& arguments,
                                           uint64_t offset, uint32_t draw_count, uint32_t stride) {
    Impl& impl = *impl_;
    if (!impl.cmd_draw_indexed_indirect || !list.handle_ || !arguments.NativeHandle()) {
        return;
    }
    impl.cmd_draw_indexed_indirect(static_cast<VkCommandBuffer>(list.handle_),
                                   static_cast<VkBuffer>(arguments.NativeHandle()), offset,
                                   draw_count, stride);
}

void VulkanBackend::CmdCopyBuffer(CommandList& list, const Buffer& source,
                                  const Buffer& destination, uint64_t source_offset,
                                  uint64_t destination_offset, uint64_t size) {
    Impl& impl = *impl_;
    if (!impl.cmd_copy_buffer || !list.handle_ || !source.NativeHandle() ||
        !destination.NativeHandle()) {
        return;
    }
    VkBufferCopy region{};
    region.srcOffset = source_offset;
    region.dstOffset = destination_offset;
    region.size = size;
    impl.cmd_copy_buffer(static_cast<VkCommandBuffer>(list.handle_),
                         static_cast<VkBuffer>(source.NativeHandle()),
                         static_cast<VkBuffer>(destination.NativeHandle()), 1, &region);
}

// --- The render passes -------------------------------------------------------

void VulkanBackend::CmdBeginRendering(CommandList& list, const RenderingDesc& desc) {
    Impl& impl = *impl_;
    if (!impl.cmd_begin_rendering || !list.handle_ || desc.color_count == 0 ||
        desc.width == 0 || desc.height == 0) {
        return;
    }
    VkRenderingAttachmentInfo attachments[4]{};
    uint32_t attachment_count = 0;
    for (uint32_t i = 0; i < desc.color_count && i < 4u; ++i) {
        const ColorAttachment& color = desc.colors[i];
        if (!color.view) {
            continue;
        }
        VkRenderingAttachmentInfo& attachment = attachments[attachment_count++];
        attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attachment.imageView = static_cast<VkImageView>(color.view);
        attachment.imageLayout = color.layout;
        attachment.resolveImageLayout = gpu::vk::kImageLayoutUndefined;
        attachment.loadOp = color.clear ? VK_LOAD_OP_CLEAR : VK_LOAD_OP_LOAD;
        attachment.storeOp = VK_STORE_OP_STORE;
        for (int channel = 0; channel < 4; ++channel) {
            attachment.clearValue.value.color[channel] = color.clear_color[channel];
        }
    }
    if (attachment_count == 0) {
        return;
    }
    VkRenderingAttachmentInfo depth_attachment{};
    const bool has_depth =
        desc.depth_view != nullptr && desc.depth_format != gpu::vk::kFormatUndefined;
    if (has_depth) {
        depth_attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depth_attachment.imageView = static_cast<VkImageView>(desc.depth_view);
        depth_attachment.imageLayout = desc.depth_layout;
        depth_attachment.loadOp = desc.depth_clear ? VK_LOAD_OP_CLEAR : VK_LOAD_OP_LOAD;
        depth_attachment.storeOp = VK_STORE_OP_STORE;
        depth_attachment.clearValue.value.depth_stencil.depth = desc.depth_clear_value;
        depth_attachment.clearValue.value.depth_stencil.stencil = 0;
    }
    VkRenderingInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    info.renderArea = VkRect2D{0, 0, desc.width, desc.height};
    info.layerCount = 1;
    info.viewMask = 0;
    info.colorAttachmentCount = attachment_count;
    info.pColorAttachments = attachments;
    info.pDepthAttachment = has_depth ? &depth_attachment : nullptr;
    impl.cmd_begin_rendering(static_cast<VkCommandBuffer>(list.handle_), &info);
}

void VulkanBackend::CmdEndRendering(CommandList& list) {
    Impl& impl = *impl_;
    if (!impl.cmd_end_rendering || !list.handle_) {
        return;
    }
    impl.cmd_end_rendering(static_cast<VkCommandBuffer>(list.handle_));
}

// --- The swap chain ----------------------------------------------------------

VulkanBackend::Swapchain::Swapchain(Swapchain&& other) noexcept
    : handle_(other.handle_),
      surface_(other.surface_),
      images_(std::move(other.images_)),
      views_(std::move(other.views_)),
      width_(other.width_),
      height_(other.height_),
      format_(other.format_),
      color_space_(other.color_space_),
      hdr10_(other.hdr10_),
      hdr_metadata_applied_(other.hdr_metadata_applied_),
      present_timing_(other.present_timing_),
      timing_absolute_(other.timing_absolute_),
      timing_relative_(other.timing_relative_),
      timing_stage_mask_(other.timing_stage_mask_),
      timing_time_domain_id_(other.timing_time_domain_id_),
      refresh_duration_ns_(other.refresh_duration_ns_),
      next_present_id_(other.next_present_id_),
      last_present_id_(other.last_present_id_),
      last_present_time_ns_(other.last_present_time_ns_),
      semaphore_(other.semaphore_),
      render_finished_(other.render_finished_),
      retired_semaphore_(other.retired_semaphore_),
      owner_(other.owner_) {
    other.handle_ = nullptr;
    other.surface_ = nullptr;
    other.images_.clear();
    other.views_.clear();
    other.semaphore_ = nullptr;
    other.render_finished_ = nullptr;
    other.retired_semaphore_ = nullptr;
    other.owner_ = nullptr;
    other.color_space_ = gpu::vk::kColorSpaceSrgbNonlinear;
    other.hdr10_ = false;
    other.hdr_metadata_applied_ = false;
    other.present_timing_ = false;
    other.timing_absolute_ = false;
    other.timing_relative_ = false;
    other.timing_stage_mask_ = 0;
    other.timing_time_domain_id_ = 0;
    other.refresh_duration_ns_ = 0;
    other.next_present_id_ = 0;
    other.last_present_id_ = 0;
    other.last_present_time_ns_ = 0;
}

VulkanBackend::Swapchain& VulkanBackend::Swapchain::operator=(Swapchain&& other) noexcept {
    if (this != &other) {
        handle_ = other.handle_;
        surface_ = other.surface_;
        images_ = std::move(other.images_);
        views_ = std::move(other.views_);
        width_ = other.width_;
        height_ = other.height_;
        format_ = other.format_;
        color_space_ = other.color_space_;
        hdr10_ = other.hdr10_;
        hdr_metadata_applied_ = other.hdr_metadata_applied_;
        present_timing_ = other.present_timing_;
        timing_absolute_ = other.timing_absolute_;
        timing_relative_ = other.timing_relative_;
        timing_stage_mask_ = other.timing_stage_mask_;
        timing_time_domain_id_ = other.timing_time_domain_id_;
        refresh_duration_ns_ = other.refresh_duration_ns_;
        next_present_id_ = other.next_present_id_;
        last_present_id_ = other.last_present_id_;
        last_present_time_ns_ = other.last_present_time_ns_;
        semaphore_ = other.semaphore_;
        render_finished_ = other.render_finished_;
        retired_semaphore_ = other.retired_semaphore_;
        owner_ = other.owner_;
        other.handle_ = nullptr;
        other.surface_ = nullptr;
        other.images_.clear();
        other.views_.clear();
        other.semaphore_ = nullptr;
        other.render_finished_ = nullptr;
        other.retired_semaphore_ = nullptr;
        other.owner_ = nullptr;
        other.color_space_ = gpu::vk::kColorSpaceSrgbNonlinear;
        other.hdr10_ = false;
        other.hdr_metadata_applied_ = false;
        other.present_timing_ = false;
        other.timing_absolute_ = false;
        other.timing_relative_ = false;
        other.timing_stage_mask_ = 0;
        other.timing_time_domain_id_ = 0;
        other.refresh_duration_ns_ = 0;
        other.next_present_id_ = 0;
        other.last_present_id_ = 0;
        other.last_present_time_ns_ = 0;
    }
    return *this;
}

VulkanBackend::Swapchain::~Swapchain() {
    if (!owner_ || !owner_->impl_) {
        return;
    }
    Impl& impl = *owner_->impl_;
    if (impl.device && impl.destroy_semaphore) {
        if (render_finished_) {
            impl.destroy_semaphore(impl.device, static_cast<VkSemaphore>(render_finished_),
                                   nullptr);
        }
        if (semaphore_) {
            impl.destroy_semaphore(impl.device, static_cast<VkSemaphore>(semaphore_), nullptr);
        }
        if (retired_semaphore_) {
            impl.destroy_semaphore(impl.device, static_cast<VkSemaphore>(retired_semaphore_),
                                   nullptr);
        }
    }
    for (void* view : views_) {
        if (impl.device && impl.destroy_image_view && view) {
            impl.destroy_image_view(impl.device, static_cast<VkImageView>(view), nullptr);
        }
    }
    if (impl.device && impl.destroy_swapchain && handle_) {
        impl.destroy_swapchain(impl.device, static_cast<VkSwapchainKHR>(handle_), nullptr);
    }
    if (impl.instance && impl.destroy_surface && surface_) {
        impl.destroy_surface(impl.instance, static_cast<VkSurfaceKHR>(surface_), nullptr);
    }
}

void* VulkanBackend::Swapchain::NativeImage(uint32_t index) const {
    if (index >= images_.size()) {
        return nullptr;
    }
    return images_[index];
}

void* VulkanBackend::Swapchain::ImageView(uint32_t index) const {
    if (index >= views_.size()) {
        return nullptr;
    }
    return views_[index];
}

Status VulkanBackend::CreateSwapchain(const SwapchainDesc& desc, Swapchain& out) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
#if defined(_WIN32)
    if (!desc.window) {
        return Status::Error(StatusCode::InvalidArgument, "the swap chain has no window");
    }
#endif
    Impl& impl = *impl_;
    if (!impl.create_swapchain || !impl.get_swapchain_images || !impl.create_image_view) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan swap chain functions");
    }

    VkSurfaceKHR surface = nullptr;
#if defined(_WIN32)
    VkSurfaceKHRCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SURFACE_KHR_CREATE_INFO;
    sci.hinstance = GetModuleHandleW(nullptr);
    sci.hwnd = desc.window;
    if (!impl.create_surface) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan surface functions");
    }
    if (impl.create_surface(impl.instance, &sci, nullptr, &surface) != VK_SUCCESS || !surface) {
        return Status::Error(StatusCode::DeviceError, "vkCreateWin32KHRSurface failed");
    }
#else
    // Linux: build a VkSurfaceKHR from desc.window through VK_KHR_xlib_surface
    // (desc.window is an X11 Window, opened with XOpenDisplay(nullptr)) or
    // VK_KHR_wayland_surface (desc.window is a wl_surface*).
    if (!impl.create_xlib_surface && !impl.create_wayland_surface) {
        return Status::Error(StatusCode::DeviceError,
                             "no Vulkan Linux surface creation function loaded");
    }
    if (desc.window == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "the swap chain has no window");
    }
    if (impl.create_xlib_surface) {
        // Open the default X11 display without linking libX11 at compile time.
        // XOpenDisplay(nullptr) opens the default display; the explicit
        // signature avoids the empty-parameter alias GCC rejects on a call.
        using PFN_XOpenDisplay = void* (*)(const char*);
        auto* xlib = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
        if (xlib) {
            auto xopen_display = reinterpret_cast<PFN_XOpenDisplay>(
                dlsym(xlib, "XOpenDisplay"));
            if (xopen_display) {
                void* dpy = xopen_display(nullptr);
                if (dpy) {
                    VkXlibSurfaceCreateInfoKHR sci{};
                    sci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
                    sci.dpy = dpy;
                    sci.window = reinterpret_cast<unsigned long>(desc.window);
                    if (impl.create_xlib_surface(impl.instance, &sci, nullptr,
                                                 &surface) != VK_SUCCESS ||
                        !surface) {
                        return Status::Error(StatusCode::DeviceError,
                                             "vkCreateXlibSurfaceKHR failed");
                    }
                }
            }
        }
    }
    if (!surface && impl.create_wayland_surface) {
        VkWaylandSurfaceCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
        sci.surface = desc.window;
        if (impl.create_wayland_surface(impl.instance, &sci, nullptr, &surface) !=
                VK_SUCCESS ||
            !surface) {
            return Status::Error(StatusCode::DeviceError,
                                 "vkCreateWaylandSurfaceKHR failed");
        }
    }
    if (!surface) {
        return Status::Error(StatusCode::DeviceError,
                             "could not create a Vulkan surface for the window");
    }
#endif

    // The console's swap chain: the FIFO presentation mode always exists,
    // the others need the presentation extensions.
    bool uses_ma = false;
    const char* mode = gpu::vk::TranslatePresentMode(desc.swap_effect, &uses_ma);
    uint32_t present_mode = VK_PRESENT_MODE_FIFO_KHR;
    if (uses_ma && impl.get_present_modes) {
        uint32_t mode_count = 0;
        if (impl.get_present_modes(impl.physical_device, surface, &mode_count, nullptr) ==
                VK_SUCCESS &&
            mode_count > 0) {
            std::vector<VkPresentModeKHR> modes(mode_count);
            impl.get_present_modes(impl.physical_device, surface, &mode_count, modes.data());
            for (VkPresentModeKHR candidate : modes) {
                if (std::strcmp(mode, "VK_PRESENT_MODE_MAILBOX_KHR") == 0 && candidate == 2u) {
                    present_mode = candidate;
                    break;
                }
            }
        }
    }

    // The graphics queue has to be the one the surface is presented from.
    if (impl.get_surface_support) {
        VkBool32 supported = 0;
        if (impl.get_surface_support(impl.physical_device, impl.queue_family, surface, &supported) ==
                VK_SUCCESS &&
            !supported) {
            if (impl.destroy_surface) {
                impl.destroy_surface(impl.instance, surface, nullptr);
            }
            return Status::Error(StatusCode::DeviceError,
                                 "the Vulkan graphics queue cannot present to the window");
        }
    }

    // The surface's own limits: the extent it wants, the number of images it
    // allows and the usage and composite alpha it supports.
    uint32_t extent_width = desc.width;
    uint32_t extent_height = desc.height;
    uint32_t image_count = gpu::vk::TranslateSwapchainImageCount(desc.buffer_count);
    uint32_t composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    uint32_t image_usage = gpu::vk::TranslateSwapchainUsage(image_count, desc.srgb);
    if (impl.get_surface_capabilities) {
        VkSurfaceCapabilitiesKHR capabilities{};
        if (impl.get_surface_capabilities(impl.physical_device, surface, &capabilities) ==
            VK_SUCCESS) {
            if (capabilities.currentExtent[0] != VK_SURFACE_EXTENT_SENTINEL) {
                extent_width = capabilities.currentExtent[0];
                extent_height = capabilities.currentExtent[1];
            } else {
                const uint32_t min_width = capabilities.minImageExtent[0];
                const uint32_t min_height = capabilities.minImageExtent[1];
                const uint32_t max_width = capabilities.maxImageExtent[0];
                const uint32_t max_height = capabilities.maxImageExtent[1];
                extent_width = std::max(min_width, std::min(extent_width, max_width));
                extent_height = std::max(min_height, std::min(extent_height, max_height));
            }
            if (capabilities.maxImageCount > 0) {
                image_count = std::min(image_count, capabilities.maxImageCount);
            }
            image_count = std::max(image_count, capabilities.minImageCount);
            if ((capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0) {
                if ((capabilities.supportedCompositeAlpha &
                     VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0) {
                    composite_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
                } else if ((capabilities.supportedCompositeAlpha &
                            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) != 0) {
                    composite_alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
                } else if ((capabilities.supportedCompositeAlpha &
                            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) != 0) {
                    composite_alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
                }
            }
            if (capabilities.supportedUsageFlags != 0) {
                image_usage &= capabilities.supportedUsageFlags;
            }
        }
    }
    // A swap chain image is always presented from a colour attachment. The
    // requested usage is masked against what the surface supports, so the mask
    // can drop the bit; forcing it back in would ask the driver for a usage the
    // surface has already said it cannot take. Say so instead.
    if ((image_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0) {
        if (impl.destroy_surface) {
            impl.destroy_surface(impl.instance, surface, nullptr);
        }
        return Status::Error(StatusCode::DeviceError,
                             "the surface does not support colour attachment usage");
    }

    if (extent_width == 0u || extent_height == 0u) {
        if (impl.destroy_surface) {
            impl.destroy_surface(impl.instance, surface, nullptr);
        }
        return Status::Error(StatusCode::InvalidArgument,
                             "the swap chain has no render area (the window is minimised)");
    }

    // Issue #1006: the surface's format and color-space negotiation. The
    // device-free plan picks the console's requested format in sRGB unless
    // HDR10/PQ was requested and both the colorspace extension and the
    // mastering-metadata extension are enabled and the surface offers a
    // 10-bit HDR10 ST2084 format; every other case is the clean sRGB fallback.
    std::vector<gpu::vk::SwapchainSurfaceFormat> plan_formats;
    if (impl.get_surface_formats) {
        uint32_t format_count = 0;
        if (impl.get_surface_formats(impl.physical_device, surface, &format_count, nullptr) ==
                VK_SUCCESS &&
            format_count > 0) {
            std::vector<VkSurfaceFormatKHR> formats(format_count);
            impl.get_surface_formats(impl.physical_device, surface, &format_count, formats.data());
            plan_formats.reserve(formats.size());
            for (const VkSurfaceFormatKHR& candidate : formats) {
                gpu::vk::SwapchainSurfaceFormat entry;
                entry.format = candidate.format;
                entry.color_space = candidate.colorSpace;
                plan_formats.push_back(entry);
            }
        }
    }
    gpu::vk::HdrSwapchainCaps hdr_caps;
    hdr_caps.hdr10_requested = desc.hdr10 || EnvSwitchEnabled("BLACKWALL_HDR10");
    hdr_caps.swapchain_colorspace_extension = adapter_info_.supports_swapchain_colorspace;
    hdr_caps.hdr_metadata_extension = adapter_info_.hdr_metadata_enabled;
    hdr_caps.preferred_format = desc.format;
    const gpu::vk::HdrSwapchainPlan hdr_plan = gpu::vk::PlanHdrSwapchain(
        hdr_caps, plan_formats.empty() ? nullptr : plan_formats.data(), plan_formats.size());
    const uint32_t surface_format = hdr_plan.format;
    const uint32_t surface_color_space = hdr_plan.color_space;

    // Issue #1006: present timing is only enabled for a swap chain when the
    // surface itself supports it; VK_EXT_present_timing makes surface support
    // a per-surface capability. Everything else keeps the legacy FIFO path.
    bool chain_present_timing = adapter_info_.present_timing_enabled;
    bool chain_timing_absolute = adapter_info_.present_timing_absolute;
    bool chain_timing_relative = adapter_info_.present_timing_relative;
    uint32_t chain_timing_stages = VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT |
                                   VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;
    if (chain_present_timing) {
        if (!impl.get_surface_capabilities2) {
            chain_present_timing = false;
        } else {
            VkPhysicalDeviceSurfaceInfo2KHR surface_info{};
            surface_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
            surface_info.surface = surface;
            VkPresentTimingSurfaceCapabilitiesEXT timing_caps{};
            timing_caps.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT;
            VkSurfaceCapabilities2KHR caps2{};
            caps2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
            caps2.pNext = &timing_caps;
            if (impl.get_surface_capabilities2(impl.physical_device, &surface_info, &caps2) ==
                    VK_SUCCESS &&
                timing_caps.presentTimingSupported != 0) {
                chain_timing_absolute =
                    chain_timing_absolute && timing_caps.presentAtAbsoluteTimeSupported != 0;
                chain_timing_relative =
                    chain_timing_relative && timing_caps.presentAtRelativeTimeSupported != 0;
                if (timing_caps.presentStageQueries != 0) {
                    chain_timing_stages = timing_caps.presentStageQueries;
                }
            } else {
                chain_present_timing = false;
            }
        }
    }
    if (!chain_present_timing) {
        chain_timing_absolute = false;
        chain_timing_relative = false;
    }

    VkSwapchainCreateInfoKHR scci{};
    scci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    scci.flags = 0;
    if (chain_present_timing) {
        scci.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT |
                      VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
    }
    scci.surface = surface;
    scci.minImageCount = image_count;
    scci.imageFormat = surface_format;
    scci.imageColorSpace = surface_color_space;
    scci.imageExtent = {extent_width, extent_height};
    scci.imageArrayLayers = 1;
    scci.imageUsage = image_usage;
    scci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    scci.compositeAlpha = composite_alpha;
    scci.presentMode = present_mode;
    scci.clipped = 1;
    VkSwapchainKHR swapchain = nullptr;
    if (impl.create_swapchain(impl.device, &scci, nullptr, &swapchain) != VK_SUCCESS ||
        !swapchain) {
        if (impl.destroy_surface) {
            impl.destroy_surface(impl.instance, surface, nullptr);
        }
        return Status::Error(StatusCode::DeviceError, "vkCreateSwapchainKHR failed");
    }

    uint32_t count = 0;
    if (impl.get_swapchain_images(impl.device, swapchain, &count, nullptr) != VK_SUCCESS) {
        impl.destroy_swapchain(impl.device, swapchain, nullptr);
        impl.destroy_surface(impl.instance, surface, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkGetSwapchainImagesKHR failed");
    }
    std::vector<VkImage> images(count);
    impl.get_swapchain_images(impl.device, swapchain, &count, images.data());

    std::vector<void*> views;
    views.reserve(images.size());
    for (VkImage image : images) {
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = surface_format;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        VkImageView view = nullptr;
        if (impl.create_image_view(impl.device, &vci, nullptr, &view) != VK_SUCCESS) {
            break;
        }
        views.push_back(view);
    }

    // Issue #1006: apply the HDR10 mastering-display metadata when the plan
    // selected HDR10/PQ and the device enabled VK_EXT_hdr_metadata.
    bool hdr_metadata_applied = false;
    if (hdr_plan.apply_hdr_metadata && impl.set_hdr_metadata) {
        const gpu::vk::HdrMasteringMetadata metadata = gpu::vk::DefaultHdr10Metadata();
        VkHdrMetadataEXT vk_metadata{};
        vk_metadata.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
        vk_metadata.displayPrimaryRed = VkXYColorEXT{metadata.red.x, metadata.red.y};
        vk_metadata.displayPrimaryGreen = VkXYColorEXT{metadata.green.x, metadata.green.y};
        vk_metadata.displayPrimaryBlue = VkXYColorEXT{metadata.blue.x, metadata.blue.y};
        vk_metadata.whitePoint = VkXYColorEXT{metadata.white.x, metadata.white.y};
        vk_metadata.maxLuminance = metadata.max_luminance;
        vk_metadata.minLuminance = metadata.min_luminance;
        vk_metadata.maxContentLightLevel = metadata.max_content_light_level;
        vk_metadata.maxFrameAverageLightLevel = metadata.max_frame_average_light_level;
        VkSwapchainKHR metadata_chain = swapchain;
        impl.set_hdr_metadata(impl.device, 1u, &metadata_chain, &vk_metadata);
        hdr_metadata_applied = true;
    }

    // Issue #1006: allocate the swap chain timing results queue and read the
    // display timing properties and the present-stage time domain. A chain
    // whose swap chain has no timing domain keeps the plain present path.
    bool chain_timing_active = false;
    uint64_t chain_time_domain_id = 0;
    uint64_t chain_refresh_duration_ns = 0;
    if (chain_present_timing && impl.set_present_timing_queue_size &&
        impl.get_swapchain_timing_properties && impl.get_swapchain_time_domain_properties) {
        if (impl.set_present_timing_queue_size(impl.device, swapchain, 4u) == VK_SUCCESS) {
            VkSwapchainTimingPropertiesEXT timing_props{};
            timing_props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT;
            uint64_t properties_counter = 0;
            if (impl.get_swapchain_timing_properties(impl.device, swapchain, &timing_props,
                                                     &properties_counter) == VK_SUCCESS) {
                chain_refresh_duration_ns = timing_props.refreshDuration;
            }
            VkSwapchainTimeDomainPropertiesEXT domain_props{};
            domain_props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
            uint64_t domains_counter = 0;
            if (impl.get_swapchain_time_domain_properties(impl.device, swapchain, &domain_props,
                                                          &domains_counter) == VK_SUCCESS &&
                domain_props.timeDomainCount > 0) {
                std::vector<VkTimeDomainKHR> domains(domain_props.timeDomainCount);
                std::vector<uint64_t> domain_ids(domain_props.timeDomainCount);
                domain_props.pTimeDomains = domains.data();
                domain_props.pTimeDomainIds = domain_ids.data();
                if (impl.get_swapchain_time_domain_properties(impl.device, swapchain, &domain_props,
                                                              &domains_counter) == VK_SUCCESS &&
                    domain_props.timeDomainCount > 0) {
                    bool found_domain = false;
                    for (uint32_t index = 0; index < domain_props.timeDomainCount; ++index) {
                        if (domains[index] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT) {
                            chain_time_domain_id = domain_ids[index];
                            found_domain = true;
                            break;
                        }
                    }
                    if (!found_domain) {
                        chain_time_domain_id = domain_ids[0];
                        found_domain = true;
                    }
                    chain_timing_active = found_domain;
                }
            }
        }
    }

    out.handle_ = swapchain;
    out.surface_ = surface;
    out.images_.clear();
    for (VkImage image : images) {
        out.images_.push_back(image);
    }
    out.views_ = std::move(views);
    out.width_ = extent_width;
    out.height_ = extent_height;
    out.format_ = surface_format;
    out.color_space_ = surface_color_space;
    out.hdr10_ = hdr_plan.hdr10;
    out.hdr_metadata_applied_ = hdr_metadata_applied;
    out.present_timing_ = chain_timing_active;
    out.timing_absolute_ = chain_timing_active && chain_timing_absolute;
    out.timing_relative_ = chain_timing_active && chain_timing_relative;
    out.timing_stage_mask_ = chain_timing_stages;
    out.timing_time_domain_id_ = chain_time_domain_id;
    out.refresh_duration_ns_ = chain_refresh_duration_ns;
    out.next_present_id_ = 0;
    out.last_present_id_ = 0;
    out.last_present_time_ns_ = 0;
    out.owner_ = this;
    impl.present_telemetry.hdr10 = hdr_plan.hdr10;
    impl.present_telemetry.present_wait_enabled = adapter_info_.present_wait_enabled;
    impl.present_telemetry.present_timing_enabled = chain_timing_active;
    impl.present_telemetry.refresh_duration_ns = chain_refresh_duration_ns;
    return Status::Ok();
}

Status VulkanBackend::AcquireNextImage(Swapchain& chain, uint32_t* out_index) {
    Impl& impl = *impl_;
    if (!impl.acquire_next_image || !impl.create_semaphore || !chain.NativeHandle()) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan swap chain functions");
    }
    if (!out_index) {
        return Status::Error(StatusCode::InvalidArgument, "no index to write");
    }
    // An acquire from a previous frame that was never presented would leak its
    // semaphore; the image it took has been recycled by the driver anyway.
    if (chain.semaphore_ && impl.destroy_semaphore) {
        impl.destroy_semaphore(impl.device, static_cast<VkSemaphore>(chain.semaphore_), nullptr);
        chain.semaphore_ = nullptr;
    }
    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore semaphore = nullptr;
    if (impl.create_semaphore(impl.device, &sci, nullptr, &semaphore) != VK_SUCCESS ||
        !semaphore) {
        return Status::Error(StatusCode::DeviceError, "vkCreateSemaphore failed");
    }
    uint32_t index = 0;
    const VkResult vr =
        impl.acquire_next_image(impl.device, static_cast<VkSwapchainKHR>(chain.NativeHandle()),
                                1000000000ull, semaphore, nullptr, &index);
    if (vr < 0) {
        if (impl.destroy_semaphore) {
            impl.destroy_semaphore(impl.device, semaphore, nullptr);
        }
        return Status::Error(StatusCode::DeviceError, "vkAcquireNextImageKHR failed");
    }
    chain.semaphore_ = semaphore;
    *out_index = index;
    return Status::Ok();
}

Status VulkanBackend::SubmitAndWaitForSwapchain(CommandList& list, Swapchain& chain) {
    Impl& impl = *impl_;
    if ((!impl.queue_submit && !impl.queue_submit2) || !impl.wait_for_fences ||
        !impl.create_fence || !list.handle_) {
        return Status::Error(StatusCode::DeviceError, "the command list was not recorded");
    }
    if (!chain.semaphore_) {
        return Status::Error(StatusCode::DeviceError, "the swap chain has no acquired image");
    }
    if (!impl.create_semaphore || !impl.destroy_semaphore) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan semaphore functions");
    }
    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore rendered = nullptr;
    if (impl.create_semaphore(impl.device, &sci, nullptr, &rendered) != VK_SUCCESS || !rendered) {
        return Status::Error(StatusCode::DeviceError, "vkCreateSemaphore failed");
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = nullptr;
    if (impl.create_fence(impl.device, &fci, nullptr, &fence) != VK_SUCCESS || !fence) {
        impl.destroy_semaphore(impl.device, rendered, nullptr);
        return Status::Error(StatusCode::DeviceError, "vkCreateFence failed");
    }
    // Issue #1061: reap any previously retired sync objects that have since
    // completed, then submit and wait.
    impl.ReapRetiredSwapchainSync(0ull, false);
    const VkSemaphore acquired = static_cast<VkSemaphore>(chain.semaphore_);
    const VkCommandBuffer cmd = static_cast<VkCommandBuffer>(list.handle_);
    VkResult vr = impl.SubmitSwapchain(cmd, acquired, rendered, fence);
    const bool submitted = vr == VK_SUCCESS;
    if (submitted) {
        vr = impl.wait_for_fences(impl.device, 1, &fence, 1u, 5000000000ull);
    }
    const gpu::vk::SwapchainSyncAction sync_action =
        gpu::vk::DecideSwapchainSyncAction(submitted, vr == VK_SUCCESS);
    chain.semaphore_ = nullptr;
    if (sync_action == gpu::vk::SwapchainSyncAction::AdoptRendered) {
        impl.destroy_fence(impl.device, fence, nullptr);
        // The acquire semaphore has been waited on and the render finished
        // semaphore is what the next present waits for.
        impl.destroy_semaphore(impl.device, acquired, nullptr);
        if (chain.render_finished_) {
            impl.destroy_semaphore(impl.device, static_cast<VkSemaphore>(chain.render_finished_),
                                   nullptr);
        }
        chain.render_finished_ = rendered;
        return Status::Ok();
    }
    if (sync_action == gpu::vk::SwapchainSyncAction::DestroyNow) {
        // The submit never reached the queue, so no GPU work references the
        // fence or the semaphores and destroying them now is safe.
        impl.destroy_fence(impl.device, fence, nullptr);
        impl.destroy_semaphore(impl.device, acquired, nullptr);
        impl.destroy_semaphore(impl.device, rendered, nullptr);
        return Status::Error(StatusCode::DeviceError, "the Vulkan submit failed");
    }
    // Issue #1061: the submit was queued but the fence wait timed out or
    // failed. The command buffer may still be in flight, so the fence and
    // both semaphores are retired and only destroyed once a later wait sees
    // the fence signal (or at device teardown).
    impl.RetireSwapchainSync(fence, acquired, rendered);
    return Status::Error(StatusCode::DeviceError, "the Vulkan submit failed");
}

Status VulkanBackend::Present(Swapchain& chain, uint32_t image_index) {
    Impl& impl = *impl_;
    if (!impl.queue_present || !chain.NativeHandle()) {
        return Status::Error(StatusCode::DeviceError, "Missing Vulkan swap chain functions");
    }
    const bool timing_active = chain.present_timing_ && impl.get_past_presentation_timing;
    const bool wait_active = adapter_info_.present_wait_enabled && impl.wait_for_present;
    uint64_t present_id = 0;
    if (wait_active || timing_active) {
        present_id = chain.next_present_id_ + 1u;
        if (present_id == 0u) {
            present_id = 1u;
        }
        chain.next_present_id_ = present_id;
    }

    VkPresentInfoKHR present{};
    present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    const VkSemaphore rendered = static_cast<VkSemaphore>(chain.render_finished_);
    if (chain.render_finished_) {
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &rendered;
    }
    present.swapchainCount = 1;
    const VkSwapchainKHR swapchain = static_cast<VkSwapchainKHR>(chain.NativeHandle());
    present.pSwapchains = &swapchain;
    present.pImageIndices = &image_index;

    // Issue #1006: chain the present id (v2 when present timing owns the
    // swapchain, v1 otherwise) and the timing info. With no extension enabled
    // this pNext chain stays null and the present is the plain FIFO one.
    VkPresentIdKHR present_id_info{};
    VkPresentId2KHR present_id2_info{};
    VkPresentTimingInfoEXT timing_info{};
    VkPresentTimingsInfoEXT timings_info{};
    const void* next = nullptr;
    if (present_id != 0u) {
        if (timing_active) {
            present_id2_info.sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR;
            present_id2_info.pNext = next;
            present_id2_info.swapchainCount = 1u;
            present_id2_info.pPresentIds = &present_id;
            next = &present_id2_info;
        } else if (wait_active) {
            present_id_info.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
            present_id_info.pNext = next;
            present_id_info.swapchainCount = 1u;
            present_id_info.pPresentIds = &present_id;
            next = &present_id_info;
        }
    }
    if (timing_active) {
        timing_info.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
        timing_info.pNext = nullptr;
        timing_info.flags = 0;
        timing_info.targetTime = 0;
        timing_info.timeDomainId = chain.timing_time_domain_id_;
        timing_info.presentStageQueries =
            chain.timing_stage_mask_ != 0u
                ? chain.timing_stage_mask_
                : (VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT |
                   VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT);
        timing_info.targetTimeDomainPresentStage =
            (timing_info.presentStageQueries &
             VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT) != 0u
                ? VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT
                : VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT;
        if (chain.last_present_time_ns_ != 0u && chain.refresh_duration_ns_ != 0u &&
            chain.timing_absolute_) {
            timing_info.targetTime = chain.last_present_time_ns_ + chain.refresh_duration_ns_;
        } else if (chain.refresh_duration_ns_ != 0u && chain.timing_relative_) {
            timing_info.flags = VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT;
            timing_info.targetTime = chain.refresh_duration_ns_;
        }
        timings_info.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
        timings_info.pNext = next;
        timings_info.swapchainCount = 1u;
        timings_info.pTimingInfos = &timing_info;
        next = &timings_info;
    }
    present.pNext = next;

    const VkResult vr = impl.queue_present(impl.queue, &present);
    // The presentation engine may still be waiting on the render finished
    // semaphore when vkQueuePresentKHR returns, so destroying it here would be
    // a destroy-in-use. It is retired instead and destroyed one present later,
    // which is the lifetime a ring of N frames in flight would give it.
    if (chain.render_finished_ && impl.destroy_semaphore) {
        if (chain.retired_semaphore_) {
            impl.destroy_semaphore(impl.device, static_cast<VkSemaphore>(chain.retired_semaphore_),
                                   nullptr);
        }
        chain.retired_semaphore_ = chain.render_finished_;
        chain.render_finished_ = nullptr;
    }
    if (vr != VK_SUCCESS) {
        return Status::Error(StatusCode::DeviceError, "vkQueuePresentKHR failed");
    }
    ++impl.present_telemetry.frames_presented;
    if (present_id != 0u) {
        chain.last_present_id_ = present_id;
        impl.present_telemetry.last_present_id = present_id;
    }
    if (timing_active) {
        // Read whatever timing records the presentation engine already holds.
        // Nothing is waited on here: the query is asynchronous by design.
        ++impl.present_telemetry.present_timing_queries;
        constexpr uint32_t kMaxRecords = 8u;
        constexpr uint32_t kMaxStages = 4u;
        VkPresentStageTimeEXT stage_storage[kMaxRecords][kMaxStages]{};
        VkPastPresentationTimingEXT records[kMaxRecords]{};
        for (uint32_t i = 0; i < kMaxRecords; ++i) {
            records[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
            records[i].presentStageCount = kMaxStages;
            records[i].pPresentStages = stage_storage[i];
        }
        VkPastPresentationTimingPropertiesEXT properties{};
        properties.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT;
        properties.presentationTimingCount = kMaxRecords;
        properties.pPresentationTimings = records;
        VkPastPresentationTimingInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT;
        info.flags = 0;
        info.swapchain = swapchain;
        const VkResult timing_result =
            impl.get_past_presentation_timing(impl.device, &info, &properties);
        if (timing_result >= 0) {
            uint32_t record_count = properties.presentationTimingCount;
            if (record_count > kMaxRecords) {
                record_count = kMaxRecords;
            }
            for (uint32_t r = 0; r < record_count; ++r) {
                const VkPastPresentationTimingEXT& record = records[r];
                const uint32_t stage_count =
                    record.presentStageCount < kMaxStages ? record.presentStageCount : kMaxStages;
                uint64_t sample_time = 0;
                for (uint32_t s = 0; s < stage_count; ++s) {
                    const VkPresentStageTimeEXT& stage = stage_storage[r][s];
                    if (stage.time == 0u) {
                        continue;
                    }
                    if (stage.stage == VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT) {
                        sample_time = stage.time;
                        break;
                    }
                    if (sample_time == 0u &&
                        (stage.stage == VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT ||
                         stage.stage == VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT ||
                         stage.stage == VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT)) {
                        sample_time = stage.time;
                    }
                }
                gpu::vk::ApplyPresentTimingSample(impl.present_telemetry, record.presentId,
                                                  sample_time);
                if (sample_time != 0u) {
                    chain.last_present_time_ns_ = sample_time;
                }
            }
        }
    }
    return Status::Ok();
}

Status VulkanBackend::WaitForPresent(Swapchain& chain, uint64_t present_id,
                                     uint64_t timeout_ns) {
    Impl& impl = *impl_;
    if (!impl.wait_for_present || !adapter_info_.present_wait_enabled) {
        return Status::Error(StatusCode::DeviceError,
                             "present wait is not enabled on this device");
    }
    if (!chain.NativeHandle()) {
        return Status::Error(StatusCode::InvalidArgument, "the swap chain was not created");
    }
    if (present_id == 0u) {
        return Status::Error(StatusCode::InvalidArgument, "no present id to wait for");
    }
    const uint64_t start_ns = SteadyNowNs();
    const VkResult vr =
        impl.wait_for_present(impl.device, static_cast<VkSwapchainKHR>(chain.NativeHandle()),
                              present_id, timeout_ns);
    const uint64_t end_ns = SteadyNowNs();
    const uint64_t elapsed_ns = end_ns >= start_ns ? end_ns - start_ns : 0u;
    if (vr == VK_SUCCESS) {
        gpu::vk::ApplyPresentWaitResult(impl.present_telemetry,
                                        gpu::vk::PresentWaitOutcome::Completed, elapsed_ns);
        return Status::Ok();
    }
    if (vr == VK_TIMEOUT) {
        gpu::vk::ApplyPresentWaitResult(impl.present_telemetry,
                                        gpu::vk::PresentWaitOutcome::TimedOut, elapsed_ns);
        return Status::Error(StatusCode::DeviceError, "vkWaitForPresentKHR timed out");
    }
    gpu::vk::ApplyPresentWaitResult(impl.present_telemetry,
                                    gpu::vk::PresentWaitOutcome::Failed, elapsed_ns);
    return Status::Error(StatusCode::DeviceError, "vkWaitForPresentKHR failed");
}

VulkanPresentTelemetry VulkanBackend::PresentTelemetry() const noexcept {
    if (!impl_) {
        return {};
    }
    return impl_->present_telemetry;
}

Status VulkanBackend::PresentTranslatedFrame(const gpu::bridge::Translation& translation,
                                             const FrameObjects& objects, Swapchain& chain,
                                             const PresentFrameDesc& desc,
                                             uint32_t* out_image_index) {
    if (!IsInitialized()) {
        return Status::Error(StatusCode::DeviceError, "VulkanBackend not initialized");
    }
    if (!SupportsPresentation()) {
        return Status::Error(StatusCode::DeviceError,
                             "the host has no swap chain extension to present with");
    }
    if (!chain.NativeHandle()) {
        return Status::Error(StatusCode::InvalidArgument, "the swap chain was not created");
    }
    // The frame is refused before an image is taken: a present that consumed an
    // image and recorded half a frame would leave the chain one image short.
    if (!translation.complete) {
        std::string note = "the frame names " +
                           std::to_string(translation.unsupported.size()) +
                           " commands this device cannot record";
        if (!translation.unsupported.empty()) note += ": " + translation.unsupported.front();
        return Status::Error(StatusCode::DeviceError, note);
    }

    // Issue #1006: with present wait enabled the previous frame's presentation
    // paces the next acquire. A timeout or failure is counted in the telemetry
    // and never refuses the frame: FIFO still paces the presentation engine.
    if (adapter_info_.present_wait_enabled && impl_->wait_for_present &&
        chain.LastPresentId() != 0u) {
        (void)WaitForPresent(chain, chain.LastPresentId(), 1000000000ull);
    }

    uint32_t image_index = 0;
    Status st = AcquireNextImage(chain, &image_index);
    if (!st.ok()) {
        return st;
    }

    CommandList list;
    st = BeginCommandList(list);
    if (!st.ok()) {
        return st;
    }

    // The acquired image's contents are discarded on its first use, exactly as
    // a console present's are.
    CmdTransitionSwapchainImage(list, chain, image_index, gpu::vk::ResourceState::kCommon,
                                gpu::vk::ResourceState::kCommon, true);

    RenderingDesc rendering;
    rendering.width = chain.Width();
    rendering.height = chain.Height();
    rendering.color_count = 1;
    rendering.colors[0].view = chain.ImageView(image_index);
    rendering.colors[0].layout = gpu::vk::kImageLayoutGeneral;
    rendering.colors[0].clear = desc.clear;
    for (uint32_t component = 0; component < 4; ++component) {
        rendering.colors[0].clear_color[component] = desc.clear_color[component];
    }
    rendering.color_format = desc.color_format;

    // Issue #1062: a dynamic rendering pass only admits draw commands and
    // self-dependent barriers. Compute dispatches, indirect dispatches, buffer
    // copies and cross-stage barriers are recorded with the pass closed, and
    // the pass is reopened (loading the existing attachment, no second clear)
    // before the draws that follow. The frame itself is the same recording a
    // caller would get from `RecordTranslatedFrame`.
    bool pass_open = false;
    bool cleared_once = false;
    const auto open_pass = [&]() {
        if (pass_open) return;
        RenderingDesc pass = rendering;
        pass.colors[0].clear = desc.clear && !cleared_once;
        CmdBeginRendering(list, pass);
        if (desc.set_viewport) {
            CmdSetViewport(list, 0.0f, 0.0f, static_cast<float>(chain.Width()),
                           static_cast<float>(chain.Height()), 0.0f, 1.0f);
            CmdSetScissor(list, 0, 0, chain.Width(), chain.Height());
        }
        cleared_once = true;
        pass_open = true;
    };
    const auto close_pass = [&]() {
        if (!pass_open) return;
        CmdEndRendering(list);
        pass_open = false;
    };

    const std::vector<gpu::vk::RenderPassCommandPlan> pass_plan =
        gpu::vk::PlanTranslatedFrameRenderPass(translation);
    TranslatedRecordState state;
    state.index_bound = objects.index_buffer == nullptr;
    st = Status::Ok();
    for (size_t command_index = 0; command_index < translation.commands.size();
         ++command_index) {
        if (pass_plan[command_index].end_before) close_pass();
        if (pass_plan[command_index].begin_before) open_pass();
        st = RecordTranslatedCommandRange(*this, list, translation, objects, command_index,
                                          command_index + 1, state);
        if (!st.ok()) break;
    }
    // A frame with only compute or copy work still clears the presented image.
    if (!cleared_once) open_pass();
    close_pass();

    // The frame is left in the image even when its recording failed: the pass
    // held a clear the driver has already recorded, and a present that skipped
    // the submission would leave the chain waiting on an image nothing signals.
    if (desc.readback != nullptr && st.ok()) {
        CmdTransitionSwapchainImage(list, chain, image_index, gpu::vk::ResourceState::kCommon,
                                    gpu::vk::ResourceState::kCopySource, false);
        CmdCopySwapchainImageToBuffer(list, chain, image_index, *desc.readback,
                                      gpu::vk::ResourceState::kCopySource);
        CmdTransitionSwapchainImage(list, chain, image_index, gpu::vk::ResourceState::kCopySource,
                                    gpu::vk::ResourceState::kPresent, false);
    } else {
        CmdTransitionSwapchainImage(list, chain, image_index, gpu::vk::ResourceState::kCommon,
                                    gpu::vk::ResourceState::kPresent, false);
    }

    const Status ended = EndCommandList(list);
    const Status submitted = ended.ok() ? SubmitAndWaitForSwapchain(list, chain) : ended;
    const Status presented = submitted.ok() ? Present(chain, image_index) : submitted;
    if (out_image_index != nullptr) {
        *out_image_index = image_index;
    }
    if (!st.ok()) {
        return st;
    }
    if (!presented.ok()) {
        return presented;
    }
    return Status::Ok();
}

}  // namespace blackwall
