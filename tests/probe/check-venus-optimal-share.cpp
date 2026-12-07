// SPDX-License-Identifier: MIT
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

constexpr VkExternalMemoryHandleTypeFlagBits handle_type =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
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

    void open(PFN_vkGetInstanceProcAddr icd)
    {
        get = icd;
        VkApplicationInfo application = {};
        application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        application.pApplicationName = "Venus optimal external image probe";
        application.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        args.pApplicationInfo = &application;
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

    void open_device()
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
        const char *extensions[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME};
        VkDeviceCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        args.queueCreateInfoCount = 1;
        args.pQueueCreateInfos = &task;
        args.enabledExtensionCount = 1;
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

struct Image {
    Context &owner;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkMemoryRequirements requirements = {};

    explicit Image(Context &context) : owner(context) {}
    ~Image()
    {
        if (image) DEV(owner, vkDestroyImage)(owner.device, image, nullptr);
        if (memory) DEV(owner, vkFreeMemory)(owner.device, memory, nullptr);
    }

    void create(VkFormat format, VkExtent3D extent, HANDLE source = nullptr,
                const VkMemoryRequirements *exported = nullptr)
    {
        VkExternalMemoryImageCreateInfo external = {};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = handle_type;
        VkImageCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        args.pNext = &external;
        args.imageType = VK_IMAGE_TYPE_2D;
        args.format = format;
        args.extent = extent;
        args.mipLevels = args.arrayLayers = 1;
        args.samples = VK_SAMPLE_COUNT_1_BIT;
        args.tiling = VK_IMAGE_TILING_OPTIMAL;
        args.usage = usage;
        args.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(DEV(owner, vkCreateImage)(owner.device, &args, nullptr, &image), "Create external image");

        DEV(owner, vkGetImageMemoryRequirements)(owner.device, image, &requirements);
        printf("%s image memory size=%llu alignment=%llu memoryTypes=0x%x\n", source ? "Import" : "Export",
               static_cast<unsigned long long>(requirements.size),
               static_cast<unsigned long long>(requirements.alignment), requirements.memoryTypeBits);
        if (exported && (requirements.size != exported->size || requirements.alignment != exported->alignment))
            throw std::runtime_error("Export and import image size or alignment differ");
        VkExportMemoryAllocateInfo export_info = {};
        export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        export_info.handleTypes = handle_type;
        VkImportMemoryWin32HandleInfoKHR import_info = {};
        import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
        import_info.handleType = handle_type;
        import_info.handle = source;
        VkMemoryDedicatedAllocateInfo dedicated = {};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = image;
        dedicated.pNext = source ? static_cast<void *>(&import_info) : static_cast<void *>(&export_info);
        VkMemoryAllocateInfo allocate = {};
        allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocate.pNext = &dedicated;
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = owner.type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(DEV(owner, vkAllocateMemory)(owner.device, &allocate, nullptr, &memory),
              source ? "Import KMT allocation" : "Allocate exportable memory");
        check(DEV(owner, vkBindImageMemory)(owner.device, image, memory, 0), "Bind external image");
    }

    void barrier(VkCommandBuffer command, VkImageLayout before, VkImageLayout after,
                 VkAccessFlags src, VkAccessFlags dst, uint32_t from, uint32_t to) const
    {
        VkImageMemoryBarrier image_barrier = {};
        image_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        image_barrier.oldLayout = before;
        image_barrier.newLayout = after;
        image_barrier.srcAccessMask = src;
        image_barrier.dstAccessMask = dst;
        image_barrier.srcQueueFamilyIndex = from;
        image_barrier.dstQueueFamilyIndex = to;
        image_barrier.image = image;
        image_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        DEV(owner, vkCmdPipelineBarrier)(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &image_barrier);
    }
};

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

    void create(VkExtent3D extent, VkBufferUsageFlags flags)
    {
        VkBufferCreateInfo args = {};
        args.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        args.size = VkDeviceSize(extent.width) * extent.height * sizeof(uint32_t);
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

static uint32_t pattern(uint32_t x, uint32_t y)
{
    return 0xff000000u | (((x ^ y) & 255u) << 16) | ((y & 255u) << 8) | (x & 255u);
}

static bool cross_context(Context &producer, Context &consumer, VkFormat format, VkExtent3D extent)
{
    printf("Starting fmt=%d %ux%u patterned transfer\n", format, extent.width, extent.height);
    Image original(producer), alias(consumer);
    TransferBuffer upload(producer), readback(consumer);
    original.create(format, extent);
    upload.create(extent, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    void *upload_map = nullptr;
    check(DEV(producer, vkMapMemory)(producer.device, upload.memory, 0, VK_WHOLE_SIZE, 0, &upload_map),
          "Map upload");
    auto *data = static_cast<uint32_t *>(upload_map);
    for (uint32_t y = 0; y < extent.height; ++y)
        for (uint32_t x = 0; x < extent.width; ++x)
            data[size_t(y) * extent.width + x] = pattern(x, y);
    DEV(producer, vkUnmapMemory)(producer.device, upload.memory);

    VkCommandBuffer commands = producer.begin();
    original.barrier(commands, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    VkBufferImageCopy copy = {};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = extent;
    DEV(producer, vkCmdCopyBufferToImage)(commands, upload.buffer, original.image,
                                        VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    original.barrier(commands, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT, 0, producer.family, VK_QUEUE_FAMILY_EXTERNAL);
    producer.complete(commands);
    puts("Producer patterned upload completed");

    VkMemoryGetWin32HandleInfoKHR request = {};
    request.sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
    request.handleType = handle_type;
    request.memory = original.memory;
    HANDLE shared = nullptr;
    check(DEV(producer, vkGetMemoryWin32HandleKHR)(producer.device, &request, &shared), "Export KMT allocation");
    if (!shared) throw std::runtime_error("Missing KMT allocation handle");
    alias.create(format, extent, shared, &original.requirements);
    readback.create(extent, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    puts("Consumer alias imported and bound");

    commands = consumer.begin();
    alias.barrier(commands, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0,
                  VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_EXTERNAL, consumer.family);
    DEV(consumer, vkCmdCopyImageToBuffer)(commands, alias.image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &copy);
    consumer.complete(commands);
    void *mapped = nullptr;
    check(DEV(consumer, vkMapMemory)(consumer.device, readback.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "Map readback");
    const auto *pixels = static_cast<const uint32_t *>(mapped);
    bool matched = true;
    for (uint32_t y = 0; y < extent.height && matched; ++y) {
        for (uint32_t x = 0; x < extent.width; ++x) {
            const uint32_t expected = pattern(x, y);
            const uint32_t actual = pixels[size_t(y) * extent.width + x];
            if (actual != expected) {
                printf("Pixel (%u,%u) actual=%08x expected=%08x\n", x, y, actual, expected);
                matched = false;
                break;
            }
        }
    }
    DEV(consumer, vkUnmapMemory)(consumer.device, readback.memory);
    return matched;
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc != 2)
        return 2;
    const bool optimal = !wcscmp(argv[1], L"optimal");
    WCHAR requested[2] = {};
    const bool enabled = GetEnvironmentVariableW(L"VN_TEST_EXTERNAL_OPTIMAL", requested, ARRAYSIZE(requested)) == 1 &&
                         requested[0] == L'1';
    if (enabled != optimal) {
        puts("FAIL process launch mode does not match requested tiling");
        return 2;
    }
    const HMODULE dll = LoadLibraryExW(L"venus-optimal-test.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto icd = dll ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        reinterpret_cast<void *>(GetProcAddress(dll, "vk_icdGetInstanceProcAddr"))) : nullptr;
    if (!icd) {
        puts("FAIL load test ICD");
        return 1;
    }
    printf("Test host tiling: %s\n", optimal ? "optimal" : "linear DRM modifier");
    bool passed = true, tried = false, initialized = false;
    try {
        Context producer, consumer;
        producer.open(icd);
        consumer.open(icd);
        for (VkFormat format : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {
            const bool export_ok = producer.supported(format);
            const bool import_ok = consumer.supported(format);
            if (!export_ok || !import_ok)
                continue;
            tried = true;
            if (!initialized) {
                producer.open_device();
                consumer.open_device();
                puts("Warming up producer command transport before any external image");
                producer.complete(producer.begin());
                puts("Warming up consumer command transport before any external image");
                consumer.complete(consumer.begin());
                puts("PASS both command transport warm-ups");
                initialized = true;
            }
            const VkExtent3D extents[] = {{16, 16, 1}, {1600, 900, 1}};
            for (const VkExtent3D extent : extents) {
                const bool matched = cross_context(producer, consumer, format, extent);
                printf("%s two Venus contexts fmt=%d %ux%u preserved all pixels\n",
                       matched ? "PASS" : "FAIL", format, extent.width, extent.height);
                passed &= matched;
            }
        }
    } catch (const std::exception &error) {
        printf("FAIL %s\n", error.what());
        return 1;
    }
    if (!tried) {
        puts("UNSUPPORTED: no compatible exportable and importable image format");
        return 3;
    }
    return passed ? 0 : 1;
}
