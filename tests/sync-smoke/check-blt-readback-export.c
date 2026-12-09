#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <winternl.h>
#include <d3d11.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include "viogpum.h"

struct readback_layout {
    VkDeviceSize bytes;
    VkDeviceSize first_row;
    VkDeviceSize last_row;
    VkDeviceSize row_bytes;
    ULONG width, height, pitch;
    BOOL present;
    BOOL close_window;
    BOOL restart;
    BOOL abandon;
};

static const uint32_t background = 0xffb4e7a3;
static const uint32_t first_color = 0xff1348ca;
static const uint32_t last_color = 0xffb01738;

static int verify_readback(const void *mapping, const struct readback_layout *layout, const char *name)
{
    const uint32_t *pixels = mapping;
    for (VkDeviceSize offset = 0; offset < layout->bytes; offset += sizeof(*pixels)) {
        uint32_t expected = background;
        if (layout->row_bytes && offset >= layout->first_row && offset - layout->first_row < layout->row_bytes)
            expected = first_color;
        if (layout->row_bytes && offset >= layout->last_row && offset - layout->last_row < layout->row_bytes)
            expected = last_color;
        if (pixels[offset / sizeof(*pixels)] != expected) {
            printf("%s mismatch at byte %llu: 0x%08x expected 0x%08x\n",
                   name, (unsigned long long)offset, pixels[offset / sizeof(*pixels)], expected);
            return 1;
        }
    }
    printf("%s matched all %llu bytes.\n", name, (unsigned long long)layout->bytes);
    return 0;
}

static bool present_device_lost(NTSTATUS status)
{
    return (ULONG)status == 0xc00002b6u || (ULONG)status == 0xc01e0106u ||
           (ULONG)status == 0xc01e0200u;
}

static LRESULT CALLBACK probe_window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp)
{
    if (message == WM_ERASEBKGND)
        return 1;
    if (message == WM_PAINT) {
        PAINTSTRUCT paint;
        BeginPaint(window, &paint);
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, wp, lp);
}

static bool pixel_matches(COLORREF actual, COLORREF expected)
{
    return actual != CLR_INVALID &&
           abs((int)GetRValue(actual) - (int)GetRValue(expected)) <= 2 &&
           abs((int)GetGValue(actual) - (int)GetGValue(expected)) <= 2 &&
           abs((int)GetBValue(actual) - (int)GetBValue(expected)) <= 2;
}

static int present_readback(ULONGLONG cookie, ULONG resource, ULONGLONG bytes,
                            const struct readback_layout *layout)
{
    int result = 1;
    IDXGISwapChain *swapchain = NULL;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Texture2D *backbuffer = NULL;
    ID3D11RenderTargetView *target = NULL;

    const LONG width = (LONG)layout->width;
    const LONG height = (LONG)layout->height;
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    const DWORD exstyle = WS_EX_TOPMOST;
    const HINSTANCE instance = GetModuleHandleW(NULL);
    const WNDCLASSW window_class = {
        .lpfnWndProc = probe_window_proc,
        .hInstance = instance,
        .lpszClassName = L"VgpuBarReadbackProbe",
    };
    HWND window = NULL;
    if (!RegisterClassW(&window_class))
        goto done;
    SetProcessDPIAware();
    RECT window_rect = {0, 0, width, height};
    AdjustWindowRectEx(&window_rect, style, FALSE, exstyle);
    window = CreateWindowExW(exstyle, window_class.lpszClassName, L"BGRA8 legacy Present probe",
                             style, 100, 100, window_rect.right - window_rect.left,
                             window_rect.bottom - window_rect.top, NULL, NULL, instance, NULL);
    if (!window)
        goto done;

    if (cookie) {
        char request[96];
        snprintf(request, sizeof(request), "%llx:%lu:%llu", (unsigned long long)cookie,
                 (unsigned long)resource, (unsigned long long)bytes);
        if (!SetEnvironmentVariableA("VGPU_BLT_BAR_PROBE", request))
            goto done;
    } else {
        SetEnvironmentVariableA("VGPU_BLT_BAR_PROBE", NULL);
    }

    const DXGI_SWAP_CHAIN_DESC desc = {
        .BufferDesc = {.Width = width, .Height = height, .Format = DXGI_FORMAT_B8G8R8A8_UNORM},
        .SampleDesc = {.Count = 1},
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = 1,
        .OutputWindow = window,
        .Windowed = TRUE,
        .SwapEffect = DXGI_SWAP_EFFECT_DISCARD,
    };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
        &desc, &swapchain, &device, NULL, &context);
    printf("Create DXGI legacy swapchain: 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr))
        goto done;
    hr = IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void **)&backbuffer);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)backbuffer, NULL, &target);
    printf("Create D3D11 backbuffer view: 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr))
        goto done;

    const COLORREF expected = RGB((background >> 16) & 255, (background >> 8) & 255, background & 255);
    const float clear[] = {
        cookie ? 0.0f : GetRValue(expected) / 255.0f,
        cookie ? 0.0f : GetGValue(expected) / 255.0f,
        cookie ? 0.0f : GetBValue(expected) / 255.0f,
        1.0f,
    };
    ShowWindow(window, SW_SHOWNORMAL);
    UpdateWindow(window);
    ID3D11DeviceContext_ClearRenderTargetView(context, target, clear);
    hr = IDXGISwapChain_Present(swapchain, 0, 0);
    printf("Submit DXGI legacy BAR Present: 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr))
        goto done;

    if (layout->abandon) {
        for (unsigned i = 1; i < 4; ++i) {
            hr = IDXGISwapChain_Present(swapchain, 0, 0);
            if (FAILED(hr)) {
                printf("Abandon test present failed: 0x%08lx\n", (unsigned long)hr);
                goto done;
            }
        }
        puts("Abandon test submitted four presents.");
        Sleep(6000);
        goto done;
    }

    if (layout->close_window) {
        result = 0;
        goto done;
    }

    POINT center = {width / 2, height / 2};
    ClientToScreen(window, &center);
    COLORREF actual = CLR_INVALID;
    COLORREF first_pixel = CLR_INVALID;
    unsigned presents = 1;
    const ULONGLONG end = GetTickCount64() + 2000;
    do {
        MSG message;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE))
            DispatchMessageW(&message);
        HDC screen = GetDC(NULL);
        if (screen) {
            actual = GetPixel(screen, center.x, center.y);
            ReleaseDC(NULL, screen);
        }
        if (presents == 1)
            first_pixel = actual;
        if (pixel_matches(actual, expected)) {
            result = 0;
            break;
        }
        ID3D11DeviceContext_ClearRenderTargetView(context, target, clear);
        hr = IDXGISwapChain_Present(swapchain, 0, 0);
        if (FAILED(hr)) {
            printf("Retry visible Present: 0x%08lx\n", (unsigned long)hr);
            break;
        }
        ++presents;
        Sleep(16);
    } while (GetTickCount64() < end);
    printf("Visible center pixel: 0x%08lx expected 0x%08lx (first=0x%08lx, presents=%u)\n",
           (unsigned long)actual, (unsigned long)expected, (unsigned long)first_pixel, presents);

    if (layout->restart && !result) {
        result = 1;
        puts("Visible BAR buffer held for adapter restart.");
        const ULONGLONG deadline = GetTickCount64() + 12000;
        do {
            hr = IDXGISwapChain_Present(swapchain, 0, 0);
            if (FAILED(hr)) {
                printf("Old BAR Present after restart: 0x%08lx\n", (unsigned long)hr);
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG)
                    result = 0;
                break;
            }
            Sleep(16);
        } while (GetTickCount64() < deadline);
    }

done:
    if (window)
        DestroyWindow(window);
    if (target) ID3D11RenderTargetView_Release(target);
    if (backbuffer) ID3D11Texture2D_Release(backbuffer);
    if (context) ID3D11DeviceContext_Release(context);
    if (device) ID3D11Device_Release(device);
    if (swapchain) IDXGISwapChain_Release(swapchain);
    SetEnvironmentVariableA("VGPU_BLT_BAR_PROBE", NULL);
    return result;
}

static int open_readback(const VkPhysicalDeviceIDProperties *id, HANDLE share,
                         const struct readback_layout *layout)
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
        data.ResourceInfo.BlobMem == VIOGPU_BLOB_MEM_HOST3D && data.ResourceInfo.Size >= layout->bytes) {
        result = 0;
        if (layout->row_bytes) {
            VIOGPU_RES_RELEASE_REQ release = {
                .ResHandle = allocation.hAllocation, .LookupCookie = data.ResourceInfo.LookupCookie,
            };
            data.Type = VIOGPU_RES_ACQUIRE_VIEW;
            status = D3DKMTEscape(&escape);
            printf("Acquire WDDM BAR view: 0x%08lx\n", (unsigned long)status);
            result = 1;
            if (!status) {
                if (data.ResourceInfo.UserVa && data.ResourceInfo.Size >= layout->bytes)
                    result = verify_readback((const void *)(uintptr_t)data.ResourceInfo.UserVa,
                                             layout, "WDDM BAR view");
                const ULONG resource_id = data.ResourceInfo.Id;
                const ULONGLONG resource_bytes = data.ResourceInfo.Size;
                if (layout->present && !result) {
                    data.Type = VIOGPU_BLT_BAR_SOURCE;
                    data.DataLength = sizeof(data.BltBarSource);
                    data.BltBarSource = (VIOGPU_BLT_BAR_SOURCE_REQ){
                        .LookupCookie = release.LookupCookie, .Allocation = allocation.hAllocation,
                        .Offset = (ULONG)layout->first_row, .Pitch = layout->pitch,
                        .Width = layout->width, .Height = layout->height,
                    };
                    status = D3DKMTEscape(&escape);
                    printf("Register packed BGRA8 BAR source: 0x%08lx\n", (unsigned long)status);
                    if (!status && layout->abandon) {
                        data.Type = VIOGPU_BLT_BAR_ABANDON_TEST;
                        status = D3DKMTEscape(&escape);
                        printf("Arm BAR abandon fixture: 0x%08lx\n", (unsigned long)status);
                    }
                    if (status)
                        result = 1;
                }
                data.Type = VIOGPU_RES_RELEASE_VIEW;
                data.DataLength = sizeof(release);
                data.ResRelease = release;
                status = D3DKMTEscape(&escape);
                printf("Release WDDM BAR view: 0x%08lx\n", (unsigned long)status);
                if (status)
                    result = 1;
                if (layout->present && !result)
                    result = present_readback(release.LookupCookie, resource_id, resource_bytes, layout);
            }
        }
    }

    D3DKMT_DESTROYALLOCATION destroy = {.hDevice = device.hDevice, .hResource = open.hResource};
    status = D3DKMTDestroyAllocation(&destroy);
    if (status && !(layout->restart && present_device_lost(status)))
        result = 1;
close_device:
    status = D3DKMTDestroyDevice(&(D3DKMT_DESTROYDEVICE){.hDevice = device.hDevice});
    if (status && !(layout->restart && present_device_lost(status)))
        result = 1;
close_adapter:
    if (D3DKMTCloseAdapter(&(D3DKMT_CLOSEADAPTER){.hAdapter = adapter.hAdapter}))
        result = 1;
    return result;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--present-control")) {
        const struct readback_layout control = {.width = 320, .height = 240};
        return present_readback(0, 0, 0, &control);
    }
    const bool bar_1080p = argc == 2 && !strcmp(argv[1], "--bar-1080p");
    const bool bar_4k = argc == 2 && !strcmp(argv[1], "--bar-4k");
    const bool close_window = argc == 2 && !strcmp(argv[1], "--present-close");
    const bool restart = argc == 2 && !strcmp(argv[1], "--present-restart");
    const bool abandon = argc == 2 && !strcmp(argv[1], "--present-abandon");
    const bool present = abandon || restart || close_window || (argc == 2 && !strcmp(argv[1], "--present"));
    if (argc != 1 && !bar_1080p && !bar_4k && !present) {
        puts("Usage: Check-BltReadbackExport [--bar-1080p | --bar-4k | --present | --present-close | --present-restart | --present-control]");
        return 2;
    }
    const VkDeviceSize width = present ? 320 : bar_1080p ? 1920 : 3840;
    const VkDeviceSize height = present ? 240 : bar_1080p ? 1080 : 2160;
    struct readback_layout layout = {.bytes = width * height * 4};
    if (bar_1080p || bar_4k || present) {
        layout.present = present;
        layout.close_window = close_window;
        layout.restart = restart;
        layout.abandon = abandon;
        layout.width = (ULONG)width;
        layout.height = (ULONG)height;
        layout.row_bytes = width * 4;
        layout.pitch = (ULONG)layout.row_bytes + 256;
        layout.first_row = 512;
        layout.last_row = layout.first_row + layout.pitch * (height - 1);
        layout.bytes = layout.first_row + layout.pitch * height;
        printf("BAR probe %llux%llu, offset=%llu pitch=%llu row=%llu\n",
               (unsigned long long)width, (unsigned long long)height, (unsigned long long)layout.first_row,
               (unsigned long long)layout.pitch, (unsigned long long)layout.row_bytes);
    }
    const VkDeviceSize bytes = layout.bytes;
    const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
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
    puts("Export shared readback buffer: VK_SUCCESS");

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
    vkCmdFillBuffer(cmd, buffer, 0, bytes, background);
    if (layout.row_bytes) {
        const VkMemoryBarrier before_rows = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &before_rows, 0, NULL, 0, NULL);
        vkCmdFillBuffer(cmd, buffer, layout.first_row, layout.row_bytes, first_color);
        vkCmdFillBuffer(cmd, buffer, layout.last_row, layout.row_bytes, last_color);
    }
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
    const int wddm_result = open_readback(&id, shared, &layout);
    if (layout.restart) {
        result = wddm_result;
        if (!result)
            puts("PASS: the old BAR Present context reported device loss and closed.");
        goto cleanup;
    }
    CHECK(vkMapMemory(device, memory, 0, bytes, 0, &mapped));
    if (verify_readback(mapped, &layout, "Vulkan map") || wddm_result)
        goto cleanup;
    if (layout.close_window)
        puts("PASS: legacy BAR Present returned and the window and context closed.");
    else if (layout.present)
        puts("PASS: GPU-written BGRA8 was visible after a legacy BAR Present.");
    else if (layout.row_bytes)
        puts("PASS: GPU writes, visible rows, and row padding matched through the opened WDDM BAR view.");
    else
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
