// SPDX-License-Identifier: MIT
#define VK_NO_PROTOTYPES
#pragma once
#ifdef _WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#endif
#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

constexpr VkExternalMemoryHandleTypeFlagBits handle_type =
#ifdef _WIN32
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
#else
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif
constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

static void check(VkResult result, const char *operation)
{
    if (result != VK_SUCCESS) {
        printf("%s: %d\n", operation, static_cast<int>(result));
        throw std::runtime_error(operation);
    }
}

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties amounts = {};
    PFN_vkGetInstanceProcAddr get = nullptr;
    PFN_vkGetDeviceProcAddr device_get = nullptr;

    template<typename T> T instance_fn(const char *name) const
    {
        auto fn = get(instance, name);
        if (!fn) throw std::runtime_error(name);
        return reinterpret_cast<T>(fn);
    }

    template<typename T> T device_fn(const char *name) const
    {
        auto fn = device_get(device, name);
        if (!fn) throw std::runtime_error(name);
        return reinterpret_cast<T>(fn);
    }

    ~Context()
    {
        if (pool) device_fn<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device, pool, nullptr);
        if (device) device_fn<PFN_vkDestroyDevice>("vkDestroyDevice")(device, nullptr);
        if (instance) instance_fn<PFN_vkDestroyInstance>("vkDestroyInstance")(instance, nullptr);
    }

    void open(PFN_vkGetInstanceProcAddr icd, bool modifier_test = false)
    {
        get = icd;
        VkApplicationInfo application = {};
        application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        application.pApplicationName = "Venus optimal external image probe";
        application.apiVersion = modifier_test ? VK_API_VERSION_1_2 : VK_API_VERSION_1_1;
        const char *surface = VK_KHR_SURFACE_EXTENSION_NAME;
        VkInstanceCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        args.pApplicationInfo = &application;
        if (modifier_test) {
            args.enabledExtensionCount = 1;
            args.ppEnabledExtensionNames = &surface;
        }
        const auto create = instance_fn<PFN_vkCreateInstance>("vkCreateInstance");
        check(create(&args, nullptr, &instance), "Create Venus instance");

        const auto enumerate = instance_fn<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
        uint32_t count = 0;
        check(enumerate(instance, &count, nullptr), "Count physical devices");
        if (!count) throw std::runtime_error("No physical device");
        std::vector<VkPhysicalDevice> devices(count);
        check(enumerate(instance, &count, devices.data()), "Enumerate physical devices");
        gpu = devices[0];
        VkPhysicalDeviceProperties properties = {};
        instance_fn<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")(gpu, &properties);
        printf("Venus instance adapter: %s\n", properties.deviceName);
        instance_fn<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(gpu, &amounts);
    }

    bool supported(VkFormat format)
    {
        VkPhysicalDeviceExternalImageFormatInfo external = {};
        external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        external.handleType = handle_type;
        VkPhysicalDeviceImageFormatInfo2 requested = {};
        requested.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        requested.pNext = &external;
        requested.format = format;
        requested.type = VK_IMAGE_TYPE_2D;
        requested.tiling = VK_IMAGE_TILING_OPTIMAL;
        requested.usage = usage;
        VkExternalImageFormatProperties handle = {};
        handle.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        VkImageFormatProperties2 properties = {};
        properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        properties.pNext = &handle;
        const auto query = instance_fn<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
            "vkGetPhysicalDeviceImageFormatProperties2");
        auto status = query(gpu, &requested, &properties);
        const auto &memory = handle.externalMemoryProperties;
        printf("Image capability %d: result=%d features=0x%x compatible=0x%x\n",
               format, status, memory.externalMemoryFeatures, memory.compatibleHandleTypes);
        if (status == VK_ERROR_FORMAT_NOT_SUPPORTED)
            return false;
        check(status, "External image format query");
        const auto required = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
        return (memory.externalMemoryFeatures & required) == required && (memory.compatibleHandleTypes & handle_type);
    }

    void open_device(bool modifier_test = false)
    {
        auto queues = instance_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            "vkGetPhysicalDeviceQueueFamilyProperties");
        uint32_t count = 0;
        queues(gpu, &count, nullptr);
        std::vector<VkQueueFamilyProperties> groups(count);
        queues(gpu, &count, groups.data());
        while (family < count && !(groups[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            ++family;
        if (family == count) throw std::runtime_error("No graphics queue");

        const float priority = 1;
        VkDeviceQueueCreateInfo task = {};
        task.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        task.queueFamilyIndex = family;
        task.queueCount = 1;
        task.pQueuePriorities = &priority;
#ifdef _WIN32
        const char *extensions[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                                    VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
        const uint32_t extension_count = modifier_test ? 3 : 1;
#else
        (void)modifier_test;
        const char *extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
        const uint32_t extension_count = 1;
#endif
        VkDeviceCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        args.queueCreateInfoCount = 1;
        args.pQueueCreateInfos = &task;
        args.enabledExtensionCount = extension_count;
        args.ppEnabledExtensionNames = extensions;
        device_get = instance_fn<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
        check(instance_fn<PFN_vkCreateDevice>("vkCreateDevice")(gpu, &args, nullptr, &device), "Create Venus device");
        device_fn<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(device, family, 0, &queue);
        VkCommandPoolCreateInfo pool_info = {};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.queueFamilyIndex = family;
        check(device_fn<PFN_vkCreateCommandPool>("vkCreateCommandPool")(device, &pool_info, nullptr, &pool),
              "Create command pool");
    }

    uint32_t type(uint32_t bits, VkMemoryPropertyFlags flags) const
    {
        for (uint32_t i = 0; i < amounts.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (amounts.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        throw std::runtime_error("No compatible memory type");
    }

    VkCommandBuffer begin() const
    {
        VkCommandBufferAllocateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        args.commandPool = pool;
        args.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        args.commandBufferCount = 1;
        VkCommandBuffer buffer = VK_NULL_HANDLE;
        check(device_fn<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(device, &args, &buffer),
              "Allocate command buffer");
        VkCommandBufferBeginInfo start = {};
        start.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        check(device_fn<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(buffer, &start), "Begin command buffer");
        return buffer;
    }

    void complete(VkCommandBuffer buffer) const
    {
        check(device_fn<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(buffer), "End command buffer");
        VkSubmitInfo job = {};
        job.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        job.commandBufferCount = 1;
        job.pCommandBuffers = &buffer;
        check(device_fn<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &job, VK_NULL_HANDLE), "Submit");
        check(device_fn<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(queue), "Wait for queue");
        device_fn<PFN_vkFreeCommandBuffers>("vkFreeCommandBuffers")(device, pool, 1, &buffer);
    }
};

#define DEV(ctx, fn) (ctx).device_fn<PFN_##fn>(#fn)

struct TransferBuffer {
    Context &owner;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    explicit TransferBuffer(Context &context) : owner(context) {}
    ~TransferBuffer()
    {
        if (buffer) DEV(owner, vkDestroyBuffer)(owner.device, buffer, nullptr);
        if (memory) DEV(owner, vkFreeMemory)(owner.device, memory, nullptr);
    }

    void create(VkExtent3D extent, VkBufferUsageFlags flags, uint32_t images = 1)
    {
        VkBufferCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        args.size = VkDeviceSize(extent.width) * extent.height * sizeof(uint32_t) * images;
        args.usage = flags;
        check(DEV(owner, vkCreateBuffer)(owner.device, &args, nullptr, &buffer), "Create transfer buffer");
        VkMemoryRequirements requirements = {};
        DEV(owner, vkGetBufferMemoryRequirements)(owner.device, buffer, &requirements);
        VkMemoryAllocateInfo allocate = {};
        allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = owner.type(requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(DEV(owner, vkAllocateMemory)(owner.device, &allocate, nullptr, &memory), "Allocate transfer memory");
        check(DEV(owner, vkBindBufferMemory)(owner.device, buffer, memory, 0), "Bind transfer buffer");
    }
};
