#include "blackwall/gpu/vulkan_backend.h"

#include <algorithm>
#include <cstring>
#include <vector>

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

namespace {

// Minimal Vulkan 1.0 ABI definitions (zero external SDK header dependency).
using VkResult = int32_t;
using VkFlags = uint32_t;
using VkBool32 = uint32_t;

constexpr VkResult VK_SUCCESS = 0;
constexpr uint32_t VK_STRUCTURE_TYPE_APPLICATION_INFO = 0;
constexpr uint32_t VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1;
constexpr uint32_t VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2;
constexpr uint32_t VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3;
constexpr uint32_t VK_STRUCTURE_TYPE_SUBMIT_INFO = 4;
constexpr uint32_t VK_STRUCTURE_TYPE_FENCE_CREATE_INFO = 8;
constexpr uint32_t VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12;
constexpr uint32_t VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40;
constexpr uint32_t VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x00000001u;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x00000002u;
constexpr uint32_t VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002u;
constexpr uint32_t VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x00000004u;
constexpr uint32_t VK_QUEUE_GRAPHICS_BIT = 0x00000001u;
constexpr uint32_t VK_QUEUE_COMPUTE_BIT = 0x00000002u;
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

using PFN_vkVoidFunction = void(VKAPI_PTR*)(void);
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);
using PFN_vkCreateInstance = VkResult(VKAPI_PTR*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using PFN_vkDestroyInstance = void(VKAPI_PTR*)(VkInstance, const void*);
using PFN_vkEnumeratePhysicalDevices = VkResult(VKAPI_PTR*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using PFN_vkGetPhysicalDeviceProperties = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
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
};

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
        GetProcAddress(impl_->loader, "vkGetInstanceProcAddr"));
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

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "Blackwall";
    app_info.applicationVersion = 1;
    app_info.pEngineName = "Blackwall";
    app_info.engineVersion = 1;
    app_info.apiVersion = (1u << 22) | (1u << 12);  // Vulkan 1.1

    VkInstanceCreateInfo inst_info{};
    inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_info.pApplicationInfo = &app_info;

    VkResult vr = create_instance(&inst_info, nullptr, &impl_->instance);
    if (vr != VK_SUCCESS || !impl_->instance) {
        // Retry with Vulkan 1.0 if loader/ICD is 1.0 only.
        app_info.apiVersion = (1u << 22);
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
                }
            }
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

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    vr = create_dev(impl_->physical_device, &dci, nullptr, &impl_->device);
    if (vr != VK_SUCCESS || !impl_->device) {
        Shutdown();
        return Status::Error(StatusCode::DeviceError, "vkCreateDevice failed");
    }
    get_queue(impl_->device, chosen_qf, 0, &impl_->queue);
    return Status::Ok();
}

void VulkanBackend::Shutdown() {
    if (!impl_) return;
    if (impl_->device && impl_->destroy_device) {
        impl_->destroy_device(impl_->device, nullptr);
    }
    impl_->device = nullptr;
    impl_->queue = nullptr;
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
        !impl_->wait_for_fences || !impl_->queue_submit) {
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
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vr = impl_->queue_submit(impl_->queue, 1, &si, fence);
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
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vr = impl_->queue_submit(impl_->queue, 1, &si, fence);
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

}  // namespace blackwall
