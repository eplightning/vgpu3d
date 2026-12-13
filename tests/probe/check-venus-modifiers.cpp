// SPDX-License-Identifier: MIT
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using Modifier = VkDrmFormatModifierPropertiesEXT;
constexpr auto handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
constexpr auto externalBits = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;

static void check(VkResult r, const char *name)
{
    if (r != VK_SUCCESS) {
        printf("%s returned %d\n", name, r);
        throw std::runtime_error(name);
    }
}

struct Probe {
    VkInstance instance{};
    VkPhysicalDevice gpu{};
    VkDevice device{};
    PFN_vkGetInstanceProcAddr get{};
    PFN_vkGetDeviceProcAddr dispatch{};
    PFN_vkGetPhysicalDeviceFormatProperties2 formats{};
    PFN_vkGetPhysicalDeviceImageFormatProperties2 properties{};
    PFN_vkCreateImage create{};
    PFN_vkDestroyImage destroy{};
    PFN_vkGetImageMemoryRequirements requirements{};
    PFN_vkGetImageSubresourceLayout layout{};
    PFN_vkGetImageDrmFormatModifierPropertiesEXT selected{};
    PFN_vkDestroyDevice destroyDevice{};
    PFN_vkDestroyInstance destroyInstance{};

    ~Probe()
    {
        if (device && destroyDevice) destroyDevice(device, nullptr);
        if (instance && destroyInstance) destroyInstance(instance, nullptr);
    }

    template<class T> T fn(const char *name)
    {
        auto p = device ? dispatch(device, name) : get(instance, name);
        if (!p) throw std::runtime_error(name);
        return reinterpret_cast<T>(p);
    }

    using SelectLayout = BOOL (WINAPI *)(UINT, UINT, UINT64, UINT64);
    SelectLayout selectLayout{};

    void open()
    {
        // Windows Venus hides DRM extensions from applications. Use the ICD
        // dispatch directly to inspect its private renderer translation.
        HMODULE dll = LoadLibraryExW(L"venus-probe.dll", nullptr,
            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
            printf("LoadLibrary error %lu\n", GetLastError());
            throw std::runtime_error("Load Venus ICD");
        }
        selectLayout = reinterpret_cast<SelectLayout>(reinterpret_cast<void *>(GetProcAddress(dll, "vgpuVenusFlip14")));
        get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void *>(GetProcAddress(dll, "vk_icdGetInstanceProcAddr")));
        if (!get) throw std::runtime_error("vk_icdGetInstanceProcAddr");
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_2;
        app.pApplicationName = "Venus modifier probe";
        const char *surface = VK_KHR_SURFACE_EXTENSION_NAME;
        VkInstanceCreateInfo args{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        args.pApplicationInfo = &app;
        args.enabledExtensionCount = 1;
        args.ppEnabledExtensionNames = &surface;
        check(fn<PFN_vkCreateInstance>("vkCreateInstance")(&args, nullptr, &instance), "CreateInstance");
        destroyInstance = fn<PFN_vkDestroyInstance>("vkDestroyInstance");
        const auto enumerate = fn<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
        uint32_t n = 0;
        check(enumerate(instance, &n, nullptr), "Count devices");
        std::vector<VkPhysicalDevice> devices(n);
        check(enumerate(instance, &n, devices.data()), "Enumerate devices");
        for (auto physical : devices) {
            VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceLayeredApiVulkanPropertiesKHR vk{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_VULKAN_PROPERTIES_KHR};
            vk.properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
            VkPhysicalDeviceLayeredApiPropertiesKHR layer{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_PROPERTIES_KHR, &vk};
            VkPhysicalDeviceLayeredApiPropertiesListKHR list{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_PROPERTIES_LIST_KHR};
            list.layeredApiCount = 1;
            list.pLayeredApis = &layer;
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &list};
            fn<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2")(physical, &props);
            printf("Guest %s, renderer %s driverID=%u %s %s\n", props.properties.deviceName,
                   layer.deviceName, driver.driverID, driver.driverName, driver.driverInfo);
            if (driver.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY) {
                gpu = physical;
                break;
            }
        }
        if (!gpu) throw std::runtime_error("No NVIDIA proprietary renderer reported by Venus");
        formats = fn<PFN_vkGetPhysicalDeviceFormatProperties2>("vkGetPhysicalDeviceFormatProperties2");
        properties = fn<PFN_vkGetPhysicalDeviceImageFormatProperties2>("vkGetPhysicalDeviceImageFormatProperties2");
        const auto extensions = fn<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
        check(extensions(gpu, nullptr, &n, nullptr), "Count extensions");
        std::vector<VkExtensionProperties> exts(n);
        check(extensions(gpu, nullptr, &n, exts.data()), "Enumerate extensions");
        auto has = [&](const char *name) {
            return std::any_of(exts.begin(), exts.end(), [&](const auto &e) { return !strcmp(name, e.extensionName); });
        };
        printf("Public extensions DRM=%d dma_buf=%d Win32=%d\n", has(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME),
               has(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME), has(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME));
        auto groups = fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties");
        groups(gpu, &n, nullptr);
        std::vector<VkQueueFamilyProperties> queues(n);
        groups(gpu, &n, queues.data());
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        while (q.queueFamilyIndex < n && !(queues[q.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            ++q.queueFamilyIndex;
        if (q.queueFamilyIndex == n) throw std::runtime_error("No graphics queue");
        const float priority = 1;
        q.queueCount = 1;
        q.pQueuePriorities = &priority;
        // WSI enables the underlying modifier and dma-buf extensions on the renderer.
        std::vector<const char *> enabled{VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        if (has(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME))
            enabled.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
        VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        ci.queueCreateInfoCount = 1;
        ci.pQueueCreateInfos = &q;
        ci.enabledExtensionCount = enabled.size();
        ci.ppEnabledExtensionNames = enabled.data();
        dispatch = fn<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
        check(fn<PFN_vkCreateDevice>("vkCreateDevice")(gpu, &ci, nullptr, &device), "CreateDevice");
        destroyDevice = fn<PFN_vkDestroyDevice>("vkDestroyDevice");
        create = fn<PFN_vkCreateImage>("vkCreateImage");
        destroy = fn<PFN_vkDestroyImage>("vkDestroyImage");
        layout = fn<PFN_vkGetImageSubresourceLayout>("vkGetImageSubresourceLayout");
        requirements = fn<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements");
        selected = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
            dispatch(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
        printf("Modifier identification: %s\n", selected ? "query and verify" : "singleton list");
    }

    std::vector<Modifier> enumerate(VkFormat format)
    {
        VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 fp{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
        formats(gpu, format, &fp);
        std::vector<Modifier> mods(list.drmFormatModifierCount);
        if (!mods.empty()) {
            list.pDrmFormatModifierProperties = mods.data();
            formats(gpu, format, &fp);
            mods.resize(list.drmFormatModifierCount);
        }
        return mods;
    }

    bool inspect(const Modifier &m, const VkPhysicalDeviceImageFormatInfo2 &query, VkExtent3D extent, const void *views)
    {
        VkImageDrmFormatModifierListCreateInfoEXT list{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        list.drmFormatModifierCount = 1;
        list.pDrmFormatModifiers = &m.drmFormatModifier;
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &list};
        external.handleTypes = handle;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
        ci.imageType = query.type;
        ci.tiling = query.tiling;
        ci.flags = query.flags;
        ci.usage = query.usage;
        ci.format = query.format;
        ci.extent = extent;
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        list.pNext = views;
        VkImageDrmFormatModifierExplicitCreateInfoEXT exact{
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, list.pNext};
        exact.drmFormatModifier = m.drmFormatModifier;
        exact.drmFormatModifierPlaneCount = m.drmFormatModifierPlaneCount;
        VkSubresourceLayout planes[4]{};
        exact.pPlaneLayouts = planes;
        VkMemoryRequirements original{};
        for (int pass = 0; pass < 2; ++pass) {
            if (pass) external.pNext = &exact;
            VkImage image{};
            VkResult r = create(device, &ci, nullptr, &image);
            printf("  %ux%u %s create=%d", extent.width, extent.height, pass ? "explicit" : "list", r);
            if (r != VK_SUCCESS) {
                puts("");
                if (r == VK_ERROR_DEVICE_LOST) check(r, "CreateImage");
                return false;
            }
            bool ok = true;
            if (selected) {
                VkImageDrmFormatModifierPropertiesEXT actual{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
                r = selected(device, image, &actual);
                ok = r == VK_SUCCESS && actual.drmFormatModifier == m.drmFormatModifier;
                printf(" selected=0x%016llx result=%d", actual.drmFormatModifier, r);
            }
            VkMemoryRequirements req{};
            requirements(device, image, &req);
            printf(" bytes=%llu alignment=%llu types=0x%x\n", req.size, req.alignment, req.memoryTypeBits);
            if (!pass) original = req;
            ok &= req.size && req.alignment && (req.memoryTypeBits & original.memoryTypeBits) && req.size <= original.size;
            for (uint32_t i = 0; i < m.drmFormatModifierPlaneCount; ++i) {
                VkImageSubresource plane{VkImageAspectFlags(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT << i), 0, 0};
                VkSubresourceLayout info{};
                layout(device, image, &plane, &info);
                printf("    plane=%u offset=%llu rowPitch=%llu size=%llu\n", i, info.offset, info.rowPitch, info.size);
                if (!pass) {
                    planes[i].offset = info.offset;
                    planes[i].rowPitch = info.rowPitch;
                }
                ok &= info.offset == planes[i].offset && info.rowPitch == planes[i].rowPitch &&
                      info.offset < req.size && info.rowPitch != 0;
            }
            destroy(device, image, nullptr);
            if (!ok) return false;
        }
        return true;
    }

    void viewCheck()
    {
        if (!selectLayout) throw std::runtime_error("Missing NV14 selector");
        constexpr uint64_t nv14 = 0x0300000000606014ULL;
        const VkFormat rgba[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UINT,
                                 VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_SRGB};
        const VkFormat bgra[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
        printf("Required=0x%x usage=0x%x\n", required, usage);
        for (auto fmt : {rgba[0],rgba[1],rgba[2],rgba[3],bgra[0],bgra[1],
                         VK_FORMAT_R8G8B8A8_SNORM,VK_FORMAT_R8_UNORM,VK_FORMAT_A8_UNORM_KHR}) {
            auto mods = enumerate(fmt);
            printf("Format %u modifiers=%zu\n", fmt, mods.size());
            for (auto &m : mods)
                printf("  id=0x%016llx planes=%u features=0x%x missing=0x%x\n", m.drmFormatModifier,
                       m.drmFormatModifierPlaneCount, m.drmFormatModifierTilingFeatures,
                       required & ~m.drmFormatModifierTilingFeatures);
        }

        for (unsigned variant = 0; variant < 9; ++variant) {
            VkFormat views[4]{};
            unsigned count = 0;
            bool mutableImage = true;
            const char *name = nullptr;
            switch (variant) {
            case 0: name = "BGRA-pair"; views[count++] = bgra[0]; views[count++] = bgra[1]; break;
            case 1: name = "plain"; mutableImage = false; break;
            case 2: name = "mutable-no-list"; break;
            case 3: name = "UNORM"; views[count++] = rgba[0]; break;
            case 4: name = "UNORM+sRGB"; views[count++] = rgba[0]; views[count++] = rgba[3]; break;
            case 5: name = "UNORM+UINT"; views[count++] = rgba[0]; views[count++] = rgba[1]; break;
            case 6: name = "UNORM+SINT"; views[count++] = rgba[0]; views[count++] = rgba[2]; break;
            case 7: name = "UNORM+UINT+SINT"; std::copy_n(rgba,3,views); count=3; break;
            case 8: name = "vkd3d"; std::copy_n(rgba,4,views); count=4; break;
            }
            VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
            list.viewFormatCount = count;
            list.pViewFormats = views;
            VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, count ? &list : nullptr};
            mod.drmFormatModifier = nv14;
            mod.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkPhysicalDeviceExternalImageFormatInfo ext{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,&mod};
            ext.handleType = handle;
            VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&ext};
            query.type = VK_IMAGE_TYPE_2D;
            query.format = variant ? rgba[0] : bgra[0];
            query.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            query.flags = mutableImage ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
            query.usage = usage;
            VkExternalImageFormatProperties external{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&external};
            VkResult r = properties(gpu,&query,&props);
            printf("Query %s result=%d external=0x%x compatible=0x%x\n", name, r,
                external.externalMemoryProperties.externalMemoryFeatures,
                external.externalMemoryProperties.compatibleHandleTypes);
            for (uint32_t size : {32u,37u,256u}) {
                VkExternalMemoryImageCreateInfo shared{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                       count ? &list : nullptr};
                shared.handleTypes = handle;
                VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&shared};
                ci.imageType = query.type;
                ci.format = query.format;
                ci.flags = query.flags;
                ci.usage = query.usage;
                ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                ci.extent = {size,size,1};
                ci.samples = VK_SAMPLE_COUNT_1_BIT;
                ci.mipLevels = ci.arrayLayers = 1;
                VkImage image{};
                selectLayout(size,size,0,0);
                VkResult result = create(device,&ci,nullptr,&image);
                bool tiled = selectLayout(0,0,0,0);
                printf("Selector %s %ux%u create=%d nv14=%d", name,size,size,result,tiled);
                if (result == VK_SUCCESS) {
                    VkMemoryRequirements req{};
                    requirements(device,image,&req);
                    printf(" bytes=%llu",req.size);
                    if (tiled) {
                        VkImageSubresource plane{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,0,0};
                        VkSubresourceLayout actual{};
                        layout(device,image,&plane,&actual);
                        printf(" pitch=%llu offset=%llu",actual.rowPitch,actual.offset);
                    }
                    destroy(device,image,nullptr);
                }
                puts("");
                if (result == VK_ERROR_DEVICE_LOST) check(result,"Selector");
            }
        }
        puts("View checks complete");
    }

    bool run(const char *name, VkFormat base, VkFormat srgb = VK_FORMAT_UNDEFINED)
    {
        const auto mods = enumerate(base);
        const auto views = srgb ? enumerate(srgb) : std::vector<Modifier>{};
        printf("\n%s base=%u modifiers=%zu sRGB=%u modifiers=%zu\n", name, base, mods.size(), srgb, views.size());
        VkFormat pair[] = {base, srgb};
        VkImageFormatListCreateInfo viewList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        viewList.viewFormatCount = 2;
        viewList.pViewFormats = pair;
        unsigned usable[2]{}, candidates[2]{};
        bool linear = false;
        for (const auto &m : mods) {
            const auto id = m.drmFormatModifier;
            const auto it = std::find_if(views.begin(), views.end(), [id](const auto &v) { return v.drmFormatModifier == id; });
            printf("modifier=0x%016llx %s planes=%u features=0x%x srgbFeatures=0x%x\n", id,
                   !id ? "linear" : "nonlinear", m.drmFormatModifierPlaneCount, m.drmFormatModifierTilingFeatures,
                   it == views.end() ? 0 : it->drmFormatModifierTilingFeatures);
            if (id == 0x00ffffffffffffffULL || !m.drmFormatModifierPlaneCount || m.drmFormatModifierPlaneCount > 4)
                continue;
            for (int mutableView = 0; mutableView <= !!srgb; ++mutableView) {
                const char *mode = base == VK_FORMAT_R16G16B16A16_SFLOAT ? "FLOAT" : mutableView ? "UNORM+sRGB" : "UNORM";
                VkPhysicalDeviceExternalImageFormatInfo ext{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
                ext.handleType = handle;
                if (mutableView) ext.pNext = &viewList;
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT mod{
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, &ext};
                mod.drmFormatModifier = id;
                mod.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &mod};
                query.type = VK_IMAGE_TYPE_2D;
                query.format = base;
                query.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                query.flags = mutableView ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
                query.usage = usage;
                VkExternalImageFormatProperties external{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
                VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external};
                VkResult r = properties(gpu, &query, &props);
                const auto &mem = external.externalMemoryProperties;
                const auto &caps = props.imageFormatProperties;
                const auto bits = mem.externalMemoryFeatures;
                const bool features = (m.drmFormatModifierTilingFeatures & required) == required &&
                    (!mutableView || (it != views.end() && it->drmFormatModifierPlaneCount == m.drmFormatModifierPlaneCount &&
                                      (it->drmFormatModifierTilingFeatures & required) == required));
                printf(" %s featuresOK=%d query=%d export=%d import=%d dedicatedOnly=%d compatible=0x%x max=%ux%u\n",
                       mode, features, r, !!(bits & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT),
                       !!(bits & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT), !!(bits & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT),
                       mem.compatibleHandleTypes, caps.maxExtent.width, caps.maxExtent.height);
                if (r != VK_SUCCESS && r != VK_ERROR_FORMAT_NOT_SUPPORTED && r != VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR)
                    check(r, "ImageFormatProperties2");
                if (!features || r != VK_SUCCESS || (bits & externalBits) != externalBits ||
                    !(mem.compatibleHandleTypes & handle) || !(caps.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
                    continue;
                if (id) ++candidates[mutableView];
                bool ok = true;
                for (VkExtent3D extent : {VkExtent3D{1920,1080,1}, VkExtent3D{3840,2160,1}}) {
                    if (extent.width > caps.maxExtent.width || extent.height > caps.maxExtent.height ||
                        !inspect(m, query, extent, ext.pNext))
                        ok = false;
                }
                if (!id && !mutableView) linear = ok;
                if (id && ok) ++usable[mutableView];
                printf(" %s %s %s 0x%016llx\n", !ok ? "LAYOUT_FAILED" : id ? "USABLE" : "CONTROL", name, mode, id);
            }
        }
        printf("SUMMARY %s linearControl=%d %s=%u/%u", name, linear, base == VK_FORMAT_R16G16B16A16_SFLOAT ? "FLOAT" : "UNORM", usable[0], candidates[0]);
        if (srgb) printf(" UNORM+sRGB=%u/%u", usable[1], candidates[1]);
        puts(" (layout passes / nonlinear capability matches)");
        return !mods.empty() && (linear || candidates[0] || candidates[1]);
    }
};

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        Probe probe;
        probe.open();
        if (argc == 2 && !std::strcmp(argv[1], "--views")) {
            probe.viewCheck();
            return 0;
        }
        printf("Required format features=0x%x usage=0x%x. KMT translated to renderer dma-buf. No memory export performed.\n",
               required, usage);
        if (argc == 2 && !std::strcmp(argv[1], "--fp16"))
            return probe.run("FP16", VK_FORMAT_R16G16B16A16_SFLOAT) ? 0 : 2;
        bool complete = probe.run("BGRA8", VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB);
        complete &= probe.run("RGBA8", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB);
        complete &= probe.run("A2B10G10R10", VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        puts(complete ? "Probe complete" : "INCONCLUSIVE for formats lacking both a linear control and nonlinear candidates");
        return complete ? 0 : 2;
    } catch (const std::exception &e) {
        printf("Probe failed: %s\n", e.what());
        return 1;
    }
}
