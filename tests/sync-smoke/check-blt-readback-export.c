#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <winternl.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdint.h>
#include "viogpum.h"

static int open_readback(const VkPhysicalDeviceIDProperties *id, HANDLE share, VkDeviceSize bytes)
{
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi)
        gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi)
        return 1;
#define KMT(type, name) type name = (void *)GetProcAddress(gdi, #name)
    KMT(PFND3DKMT_OPENADAPTERFROMLUID, D3DKMTOpenAdapterFromLuid);
    KMT(PFND3DKMT_CLOSEADAPTER, D3DKMTCloseAdapter);
    KMT(PFND3DKMT_CREATEDEVICE, D3DKMTCreateDevice);
    KMT(PFND3DKMT_DESTROYDEVICE, D3DKMTDestroyDevice);
    KMT(PFND3DKMT_QUERYRESOURCEINFO, D3DKMTQueryResourceInfo);
    KMT(PFND3DKMT_OPENRESOURCE, D3DKMTOpenResource);
    KMT(PFND3DKMT_DESTROYALLOCATION, D3DKMTDestroyAllocation);
    KMT(PFND3DKMT_ESCAPE, D3DKMTEscape);
#undef KMT
    if (!D3DKMTOpenAdapterFromLuid || !D3DKMTCloseAdapter || !D3DKMTCreateDevice ||
        !D3DKMTDestroyDevice || !D3DKMTQueryResourceInfo || !D3DKMTOpenResource ||
        !D3DKMTDestroyAllocation || !D3DKMTEscape)
        return 1;

    int result = 1;
    D3DKMT_OPENADAPTERFROMLUID adapter = {0};
    memcpy(&adapter.AdapterLuid, id->deviceLUID, sizeof(adapter.AdapterLuid));
    NTSTATUS status = D3DKMTOpenAdapterFromLuid(&adapter);
    printf("Open WDDM adapter: 0x%08lx\n", (unsigned long)status);
    if (status)
        return 1;
    D3DKMT_CREATEDEVICE device = {.hAdapter = adapter.hAdapter};
    status = D3DKMTCreateDevice(&device);
    printf("Create second WDDM device: 0x%08lx\n", (unsigned long)status);
    if (status)
        goto close_adapter;

    D3DKMT_HANDLE global = (D3DKMT_HANDLE)(uintptr_t)share;
    D3DKMT_QUERYRESOURCEINFO query = {.hDevice = device.hDevice, .hGlobalShare = global};
    status = D3DKMTQueryResourceInfo(&query);
    printf("Query shared buffer resource: 0x%08lx allocations=%u\n", (unsigned long)status, query.NumAllocations);
    unsigned char runtime[1024], resource[1024], private_data[1024];
    if (status || query.NumAllocations != 1 || query.PrivateRuntimeDataSize > sizeof(runtime) ||
        query.ResourcePrivateDriverDataSize > sizeof(resource) || query.TotalPrivateDriverDataSize > sizeof(private_data))
        goto close_device;

    D3DDDI_OPENALLOCATIONINFO allocation = {0};
    D3DKMT_OPENRESOURCE open = {
        .hDevice = device.hDevice, .hGlobalShare = global, .NumAllocations = 1, .pOpenAllocationInfo = &allocation,
        .pPrivateRuntimeData = runtime, .PrivateRuntimeDataSize = query.PrivateRuntimeDataSize,
        .pResourcePrivateDriverData = resource, .ResourcePrivateDriverDataSize = query.ResourcePrivateDriverDataSize,
        .pTotalPrivateDriverDataBuffer = private_data, .TotalPrivateDriverDataBufferSize = query.TotalPrivateDriverDataSize,
    };
    status = D3DKMTOpenResource(&open);
    printf("Open shared buffer resource: 0x%08lx\n", (unsigned long)status);
    if (status)
        goto close_device;

    VIOGPU_ESCAPE data = {
        .Type = VIOGPU_RES_QUERY_INFO, .DataLength = sizeof(VIOGPU_RES_INFO_REQ),
        .ResourceInfo.ResHandle = allocation.hAllocation,
    };
    if (allocation.pPrivateDriverData && allocation.PrivateDriverDataSize >= sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX)) {
        VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX info;
        memcpy(&info, allocation.pPrivateDriverData, sizeof(info));
        data.ResourceInfo.LookupCookie = info.LookupCookie;
    }
    D3DKMT_ESCAPE escape = {
        .hAdapter = adapter.hAdapter, .hDevice = device.hDevice, .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
        .pPrivateDriverData = &data, .PrivateDriverDataSize = sizeof(data),
    };
    status = D3DKMTEscape(&escape);
    printf("Query opened blob: 0x%08lx, created=%u blob=%u blob_mem=%lu bytes=%llu\n",
           (unsigned long)status, (unsigned)data.ResourceInfo.IsCreated, (unsigned)data.ResourceInfo.IsBlob,
           (unsigned long)data.ResourceInfo.BlobMem, (unsigned long long)data.ResourceInfo.Size);
    if (!status && data.ResourceInfo.IsCreated && data.ResourceInfo.IsBlob && data.ResourceInfo.Id &&
        data.ResourceInfo.BlobMem == VIOGPU_BLOB_MEM_HOST3D && data.ResourceInfo.Size >= bytes)
        result = 0;

    D3DKMT_DESTROYALLOCATION destroy = {.hDevice = device.hDevice, .hResource = open.hResource};
    if (D3DKMTDestroyAllocation(&destroy))
        result = 1;
close_device:
    if (D3DKMTDestroyDevice(&(D3DKMT_DESTROYDEVICE){.hDevice = device.hDevice}))
        result = 1;
close_adapter:
    if (D3DKMTCloseAdapter(&(D3DKMT_CLOSEADAPTER){.hAdapter = adapter.hAdapter}))
        result = 1;
    return result;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const VkDeviceSize bytes = 3840ull * 2160 * 4;
    const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const uint32_t pattern = 0x21b4e7a3;
    int result = 1;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *mapped = NULL;
#define CHECK(call) do { VkResult status = (call); if (status != VK_SUCCESS) { \
    printf("%s: %d\n", #call, status); goto cleanup; } } while (0)
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t count = 16;
    VkPhysicalDevice devices[16], physical = VK_NULL_HANDLE;
    VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = &id};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        if (driver.driverID == VK_DRIVER_ID_MESA_VENUS && id.deviceLUIDValid) {
            printf("Venus device: %s\n", props.properties.deviceName);
            physical = devices[i];
            break;
        }
    }
    if (!physical) {
        puts("No Venus device with a WDDM LUID.");
        goto cleanup;
    }
    VkExternalBufferProperties external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    VkPhysicalDeviceExternalBufferInfo external_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .usage = usage, .handleType = type,
    };
    vkGetPhysicalDeviceExternalBufferProperties(physical, &external_info, &external);
    printf("External buffer KMT features: 0x%x\n", external.externalMemoryProperties.externalMemoryFeatures);
    if (!(external.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
        goto cleanup;

    VkQueueFamilyProperties queues[32];
    count = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, queues);
    uint32_t family = 0;
    while (family < count && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        ++family;
    if (family == count)
        goto cleanup;
    const float priority = 1.0f;
    const char *extension = VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension,
    };
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    PFN_vkGetMemoryWin32HandleKHR export_handle =
        (PFN_vkGetMemoryWin32HandleKHR)(void *)vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR");
    if (!export_handle)
        goto cleanup;

    VkExternalMemoryBufferCreateInfo buffer_external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = type,
    };
    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &buffer_external, .size = bytes, .usage = usage,
    };
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory_props;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_props);
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t memory_type = 0;
    while (memory_type < memory_props.memoryTypeCount &&
           (!(requirements.memoryTypeBits & (1u << memory_type)) ||
            (memory_props.memoryTypes[memory_type].propertyFlags & flags) != flags))
        ++memory_type;
    if (memory_type == memory_props.memoryTypeCount) {
        puts("No cached, coherent host-visible memory type for the exportable buffer.");
        goto cleanup;
    }

    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buffer};
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &dedicated, .handleTypes = type,
    };
    VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &export_info,
        .allocationSize = requirements.size, .memoryTypeIndex = memory_type,
    };
    CHECK(vkAllocateMemory(device, &alloc, NULL, &memory));
    CHECK(vkBindBufferMemory(device, buffer, memory, 0));

    HANDLE shared = NULL;
    VkMemoryGetWin32HandleInfoKHR handle = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, .memory = memory, .handleType = type,
    };
    CHECK(export_handle(device, &handle, &shared));
    puts("Export shared 4K readback buffer: VK_SUCCESS");
    if (open_readback(&id, shared, bytes))
        goto cleanup;

    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo cmd_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1,
    };
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(device, &cmd_info, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdFillBuffer(cmd, buffer, 0, bytes, pattern);
    VkMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    CHECK(vkEndCommandBuffer(cmd));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    if (vkWaitForFences(device, 1, &fence, VK_TRUE, 3000000000ull) != VK_SUCCESS) {
        puts("GPU fill did not finish; leaving teardown to process exit.");
        return 1;
    }
    CHECK(vkMapMemory(device, memory, 0, bytes, 0, &mapped));
    const uint32_t *pixels = mapped;
    for (size_t i = 0; i < bytes / sizeof(*pixels); ++i) {
        if (pixels[i] != pattern) {
            printf("First readback mismatch at word %zu: 0x%x\n", i, pixels[i]);
            goto cleanup;
        }
    }
    puts("PASS: a cached Vulkan readback blob was opened on a second WDDM device and GPU-written bytes matched.");
    result = 0;
cleanup:
    if (mapped) vkUnmapMemory(device, memory);
    if (fence) vkDestroyFence(device, fence, NULL);
    if (pool) vkDestroyCommandPool(device, pool, NULL);
    if (buffer) vkDestroyBuffer(device, buffer, NULL);
    if (memory) vkFreeMemory(device, memory, NULL);
    if (device) vkDestroyDevice(device, NULL);
    if (instance) vkDestroyInstance(instance, NULL);
    return result;
#undef CHECK
}
