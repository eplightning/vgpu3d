/*
 * tearcheckvk - tearcheck through the Vulkan Win32 WSI (the path Vulkan apps and Zink windows take):
 * each frame clears a large offscreen image several times (GPU load) and then clears the swapchain
 * image to solid red or blue (alternating); a capture thread BitBlts the window from the screen every
 * ~10 ms and counts captures that contain both colours.  The first mixed captures are saved as
 * tearcheckvk-N.bmp.
 * Usage: tearcheckvk [seconds [load_clears [present_mode]]]   (default 20 40 0=IMMEDIATE, 2=FIFO)
 * Optional textures and Hz arguments after recreate enable paced texture streaming.
 * Pass zero textures and an explicit Hz to pace a fixed-frame run without streaming.
 * Streaming runs seconds × Hz frames with 1–16 textures per streaming frame.
 * Build: build/build_tests.sh.
 * SPDX-License-Identifier: MIT
 */
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "paced_frames.h"

static HWND g_hwnd;
static volatile LONG g_stop;
static LONG g_captures, g_mixed, g_red, g_blue, g_other;

static LRESULT CALLBACK
wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

static void
save_bmp(const char *name, const BITMAPINFO *bi, const void *bits, int bytes)
{
    FILE *f = fopen(name, "wb");
    if (!f)
        return;
    BITMAPFILEHEADER fh = { 0x4d42, 0, 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) };
    fh.bfSize = fh.bfOffBits + bytes;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&bi->bmiHeader, sizeof(BITMAPINFOHEADER), 1, f);
    fwrite(bits, bytes, 1, f);
    fclose(f);
}

static DWORD WINAPI
capture_thread(void *arg)
{
    (void)arg;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    POINT o = { 0, 0 };
    ClientToScreen(g_hwnd, &o);
    const int w = rc.right, h = rc.bottom;
    HDC screen = GetDC(NULL), mem = CreateCompatibleDC(screen);
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB } };
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(mem, bmp);
    Sleep(1500);
    int saved = 0, covered = 0;
    while (!g_stop) {
        BitBlt(mem, 0, 0, w, h, screen, o.x, o.y, SRCCOPY);
        GdiFlush();
        int red = 0, blue = 0, other = 0, n = 0;
        for (int y = h / 40; y < h; y += h / 20)
            for (int x = w / 64; x < w; x += w / 32) {
                const BYTE *p = (const BYTE *)bits + ((size_t)y * w + x) * 4; /* B G R A */
                if (p[2] > 180 && p[0] < 80 && p[1] < 80)
                    red++;
                else if (p[0] > 180 && p[2] < 80 && p[1] < 80)
                    blue++;
                else
                    other++;
                n++;
            }
        POINT center = { o.x + w / 2, o.y + h / 2 };
        covered += WindowFromPoint(center) != g_hwnd;
        g_captures++;
        g_other += other > n / 2;
        if (red > n / 33 && blue > n / 33) {
            g_mixed++;
            if (saved < 5) {
                char name[32];
                snprintf(name, sizeof(name), "tearcheckvk-%d.bmp", ++saved);
                save_bmp(name, &bi, bits, w * h * 4);
            }
        } else if (red >= blue) {
            g_red++;
        } else {
            g_blue++;
        }
        Sleep(10);
    }
    printf("Window center covered in %d of %ld captures\n", covered, g_captures);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return 0;
}

#define CHECK(x)                                                                                                      \
    do {                                                                                                              \
        VkResult r_ = (x);                                                                                            \
        if (r_ != VK_SUCCESS) {                                                                                       \
            printf("[FAIL] %s = %d\n", #x, r_);                                                                       \
            return 1;                                                                                                 \
        }                                                                                                             \
    } while (0)

static void
barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                         1, &b);
}

enum { STREAM_SLOTS = 2, STREAM_MAX_TEXTURES = 16, STREAM_TILE = 24 };
static const VkDeviceSize max_texture_bytes = 1024 * 1024 * 4;

struct stream_texture {
    VkImage image;
    VkDeviceMemory memory;
};

struct texture_stream {
    VkBuffer staging;
    VkDeviceMemory staging_memory;
    struct stream_texture textures[STREAM_SLOTS][STREAM_MAX_TEXTURES];
    uint32_t count;
    uint32_t uploads;
    VkDeviceSize uploaded_bytes;
};

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *properties, uint32_t bits, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < properties->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties->memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    return UINT32_MAX;
}

static VkResult
stream_init(VkDevice device, const VkPhysicalDeviceMemoryProperties *properties, struct texture_stream *stream)
{
    VkBufferCreateInfo buffer = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    buffer.size = stream->count * max_texture_bytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkResult result = vkCreateBuffer(device, &buffer, NULL, &stream->staging);
    if (result != VK_SUCCESS)
        return result;

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, stream->staging, &requirements);
    const uint32_t type = memory_type(properties, requirements.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, requirements.size, type };
    result = vkAllocateMemory(device, &allocation, NULL, &stream->staging_memory);
    if (result != VK_SUCCESS)
        return result;
    result = vkBindBufferMemory(device, stream->staging, stream->staging_memory, 0);
    if (result != VK_SUCCESS)
        return result;

    void *mapped = NULL;
    result = vkMapMemory(device, stream->staging_memory, 0, buffer.size, 0, &mapped);
    if (result != VK_SUCCESS)
        return result;
    for (uint32_t i = 0; i < stream->count; ++i)
        memset((char *)mapped + i * max_texture_bytes, 40 + 10 * i, (size_t)max_texture_bytes);
    vkUnmapMemory(device, stream->staging_memory);
    return VK_SUCCESS;
}

static VkResult
stream_upload(VkDevice device, const VkPhysicalDeviceMemoryProperties *properties, struct texture_stream *stream,
              VkCommandBuffer cb, unsigned slot, uint32_t frame)
{
    for (uint32_t i = 0; i < stream->count; ++i) {
        struct stream_texture *texture = &stream->textures[slot][i];
        vkDestroyImage(device, texture->image, NULL);
        vkFreeMemory(device, texture->memory, NULL);
        *texture = (struct stream_texture){0};

        static const uint32_t widths[] = { 256, 512, 256, 1024 };
        const uint32_t width = widths[(frame + i) % 4];
        VkImageCreateInfo image = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_B8G8R8A8_UNORM;
        image.extent = (VkExtent3D){width, width, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkResult result = vkCreateImage(device, &image, NULL, &texture->image);
        if (result != VK_SUCCESS)
            return result;
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(device, texture->image, &requirements);
        const uint32_t type = memory_type(properties, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX)
            return VK_ERROR_FEATURE_NOT_PRESENT;

        VkMemoryDedicatedAllocateInfo dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
        dedicated.image = texture->image;
        VkMemoryAllocateInfo allocation = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &dedicated, requirements.size, type };
        result = vkAllocateMemory(device, &allocation, NULL, &texture->memory);
        if (result != VK_SUCCESS)
            return result;
        result = vkBindImageMemory(device, texture->image, texture->memory, 0);
        if (result != VK_SUCCESS)
            return result;

        barrier(cb, texture->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy upload = {
            .bufferOffset = i * max_texture_bytes,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { width, width, 1 },
        };
        vkCmdCopyBufferToImage(cb, stream->staging, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &upload);
        barrier(cb, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        ++stream->uploads;
        stream->uploaded_bytes += (VkDeviceSize)width * width * 4;
    }
    return VK_SUCCESS;
}

static void
stream_draw(const struct texture_stream *stream, VkCommandBuffer cb, unsigned slot, VkImage target, VkExtent2D extent)
{
    if (extent.height < STREAM_TILE)
        return;
    for (uint32_t i = 0; i < stream->count && (i + 1) * STREAM_TILE <= extent.width; ++i) {
        VkImageCopy copy = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffset = { (int32_t)(i * STREAM_TILE), 0, 0 },
            .extent = { STREAM_TILE, STREAM_TILE, 1 },
        };
        vkCmdCopyImage(cb, stream->textures[slot][i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
}

static LONGLONG
ticks(void)
{
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

static int
compare_ticks(const void *a, const void *b)
{
    const LONGLONG x = *(const LONGLONG *)a, y = *(const LONGLONG *)b;
    return (x > y) - (x < y);
}

static void
print_frame_times(const char *label, LONGLONG *samples, uint32_t count, LONGLONG budget, double us_per_tick)
{
    if (!count)
        return;
    uint32_t missed = 0;
    for (uint32_t i = 0; i < count; ++i)
        missed += samples[i] > budget;
    qsort(samples, count, sizeof(*samples), compare_ticks);
    printf("%s: count=%u p50_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f over_budget=%u\n",
           label, count, samples[count / 2] * us_per_tick / 1000.0,
           samples[(count * 95 + 99) / 100 - 1] * us_per_tick / 1000.0,
           samples[(count * 99 + 99) / 100 - 1] * us_per_tick / 1000.0,
           samples[count - 1] * us_per_tick / 1000.0, missed);
}

int
main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    int load = argc > 2 ? atoi(argv[2]) : 40;
    VkPresentModeKHR mode = argc > 3 ? (VkPresentModeKHR)atoi(argv[3]) : VK_PRESENT_MODE_IMMEDIATE_KHR;
    /* recreate the swapchain (oldSwapchain, same window) every N frames, as a resize does */
    int recreate = argc > 4 ? atoi(argv[4]) : 0;
    int recreated = 0;
    const int texture_count = argc > 5 ? atoi(argv[5]) : 0;
    const int target_hz = argc > 6 ? atoi(argv[6]) : 120;
    const int pace_hz = !texture_count && argc > 6 ? target_hz : 0;
    if (texture_count < 0 || texture_count > STREAM_MAX_TEXTURES ||
        (texture_count && (seconds < 2 || seconds > 15 || target_hz < 30 || target_hz > 240 || recreate != 0))) {
        printf("[FAIL] streaming requires 2-15 seconds, 1-16 textures, 30-240 Hz and recreate=0\n");
        return 1;
    }
    struct texture_stream stream = { .count = (uint32_t)texture_count };
    SetProcessDPIAware();

    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "tearcheckvk";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    g_hwnd = CreateWindowA("tearcheckvk", "tearcheckvk (Vulkan WSI)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 1600,
                           900, NULL, NULL, wc.hInstance, NULL);
    SetForegroundWindow(g_hwnd);

    const char *iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    const uint32_t api_version = stream.count || pace_hz ? VK_API_VERSION_1_2 : VK_API_VERSION_1_1;
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "tearcheckvk", 1, NULL, 0, api_version };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 2, iext };
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    VkWin32SurfaceCreateInfoKHR sci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, NULL, 0, wc.hInstance, g_hwnd };
    VkSurfaceKHR surf;
    CHECK(vkCreateWin32SurfaceKHR(inst, &sci, NULL, &surf));
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        printf("[FAIL] no Vulkan device\n");
        return 1;
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(pd, &properties);
    printf("Vulkan device: %s\n", properties.deviceName);
    if (stream.count || pace_hz) {
        VkPhysicalDeviceDriverProperties driver = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 info = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver };
        if (properties.apiVersion < VK_API_VERSION_1_2) {
            printf("[FAIL] paced operation requires Vulkan 1.2\n");
            return 1;
        }
        vkGetPhysicalDeviceProperties2(pd, &info);
        if (driver.driverID != VK_DRIVER_ID_MESA_VENUS) {
            printf("[FAIL] the installed Vulkan driver is not Venus\n");
            return 1;
        }
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
    const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 1, dext };
    VkDevice dev;
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    if (pace_hz && !paced_show_venus())
        return 1;
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);

    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
    VkSwapchainCreateInfoKHR swi = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    swi.surface = surf;
    swi.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    swi.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    swi.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    swi.imageExtent = caps.currentExtent;
    swi.imageArrayLayers = 1;
    swi.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swi.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    swi.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swi.presentMode = mode;
    swi.clipped = VK_TRUE;
    VkSwapchainKHR sc;
    CHECK(vkCreateSwapchainKHR(dev, &swi, NULL, &sc));
    uint32_t nimg = 8;
    VkImage imgs[8];
    CHECK(vkGetSwapchainImagesKHR(dev, sc, &nimg, imgs));

    /* GPU load target: a 4K RGBA16F image cleared `load` times per frame */
    VkImageCreateInfo lci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    lci.imageType = VK_IMAGE_TYPE_2D;
    lci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    lci.extent = (VkExtent3D){ 3840, 2160, 1 };
    lci.mipLevels = lci.arrayLayers = 1;
    lci.samples = VK_SAMPLE_COUNT_1_BIT;
    lci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage loadimg;
    CHECK(vkCreateImage(dev, &lci, NULL, &loadimg));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, loadimg, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t mt = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            mt = i;
            break;
        }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt };
    VkDeviceMemory loadmem;
    CHECK(vkAllocateMemory(dev, &mai, NULL, &loadmem));
    CHECK(vkBindImageMemory(dev, loadimg, loadmem, 0));
    if (stream.count)
        CHECK(stream_init(dev, &mp, &stream));

    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBuffer cbs[2];
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2 };
    vkAllocateCommandBuffers(dev, &cai, cbs);
    VkFence fences[2];
    VkSemaphore acq[2], done[8];
    VkSemaphoreCreateInfo sei = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (int i = 0; i < 2; i++) {
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT };
        CHECK(vkCreateFence(dev, &fci, NULL, &fences[i]));
        CHECK(vkCreateSemaphore(dev, &sei, NULL, &acq[i]));
    }
    const uint32_t done_count = stream.count || pace_hz ? nimg : 2;
    for (uint32_t i = 0; i < done_count; ++i)
        CHECK(vkCreateSemaphore(dev, &sei, NULL, &done[i]));

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const uint32_t target_frames = stream.count ? (uint32_t)(seconds * target_hz) : 0;
    const LONGLONG budget = stream.count ? frequency.QuadPart / target_hz : 0;
    const double us_per_tick = 1e6 / frequency.QuadPart;
    LONGLONG *stream_frames = NULL, *quiet_frames = NULL;
    uint32_t stream_frame_count = 0, quiet_frame_count = 0;
    HANDLE pace_timer = NULL;
    if (stream.count) {
        stream_frames = calloc(target_frames, sizeof(*stream_frames));
        quiet_frames = calloc(target_frames, sizeof(*quiet_frames));
        pace_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!pace_timer || !stream_frames || !quiet_frames) {
            printf("[FAIL] could not initialize streaming timers or frame statistics\n");
            return 1;
        }
        printf("Streaming: frames=%u target_hz=%d textures_per_stream_frame=%u, four frames out of 36\n",
               target_frames, target_hz, stream.count);
    }

    struct paced_frames paced = { 0 };
    if (!paced_frames_init(&paced, seconds, pace_hz))
        return 1;
    HANDLE cap = paced.hz ? NULL : CreateThread(NULL, 0, capture_thread, NULL, 0, NULL);
    const ULONGLONG start = GetTickCount64(), end = start + (ULONGLONG)seconds * 1000;
    uint32_t frame = 0, wait_count = 0;
    LONGLONG wait_ticks = 0, longest_wait = 0;
    MSG msg;
    while (paced.hz ? frame < paced.target + paced.warmup :
           stream.count ? frame < target_frames : GetTickCount64() < end) {
        const LONGLONG frame_start = stream.count || paced.hz ? ticks() : 0;
        const int stream_this_frame = stream.count && frame % 36 < 4;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (recreate > 0 && frame > 0 && frame % recreate == 0) {
            vkQueueWaitIdle(q);
            swi.oldSwapchain = sc;
            VkSwapchainKHR nsc;
            if (vkCreateSwapchainKHR(dev, &swi, NULL, &nsc) != VK_SUCCESS) {
                printf("recreate failed\n");
                break;
            }
            vkDestroySwapchainKHR(dev, sc, NULL);
            sc = nsc;
            uint32_t n = 8;
            vkGetSwapchainImagesKHR(dev, sc, &n, imgs);
            recreated++;
        }
        const unsigned s = frame & 1;
        /* adapter restarts (driver updates) lose the device; stop cleanly */
        LARGE_INTEGER wait_start, wait_end;
        QueryPerformanceCounter(&wait_start);
        VkResult vr = vkWaitForFences(dev, 1, &fences[s], VK_TRUE, 3000000000ULL);
        QueryPerformanceCounter(&wait_end);
        if (vr != VK_SUCCESS) {
            printf("[FAIL] vkWaitForFences returned %d\n", vr);
            break;
        }
        const LONGLONG elapsed = wait_end.QuadPart - wait_start.QuadPart;
        wait_ticks += elapsed;
        if (elapsed > longest_wait)
            longest_wait = elapsed;
        ++wait_count;
        vkResetFences(dev, 1, &fences[s]);
        uint32_t idx;
        vr = vkAcquireNextImageKHR(dev, sc, UINT64_MAX, acq[s], VK_NULL_HANDLE, &idx);
        if (vr < 0) {
            printf("device lost: acquire %d\n", vr);
            break;
        }
        VkCommandBuffer cb = cbs[s];
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CHECK(vkBeginCommandBuffer(cb, &bi));
        if (stream_this_frame)
            CHECK(stream_upload(dev, &mp, &stream, cb, s, frame));
        barrier(cb, loadimg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        for (int i = 0; i < load; i++) {
            VkClearColorValue lc = { .float32 = { (float)i, 0, 0, 1 } };
            vkCmdClearColorImage(cb, loadimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &lc, 1, &rng);
            barrier(cb, loadimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        barrier(cb, imgs[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue cc = { .float32 = { s ? 0.f : 1.f, 0.f, s ? 1.f : 0.f, 1.f } };
        vkCmdClearColorImage(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
        if (stream.count) {
            barrier(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            stream_draw(&stream, cb, s, imgs[idx], swi.imageExtent);
        }
        barrier(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        CHECK(vkEndCommandBuffer(cb));
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSemaphore *present_done = &done[stream.count || paced.hz ? idx : (uint32_t)s];
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &acq[s], &ws, 1, &cb, 1, present_done };
        vr = vkQueueSubmit(q, 1, &si, fences[s]);
        if (vr < 0) {
            printf("device lost: submit %d\n", vr);
            break;
        }
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, present_done, 1, &sc, &idx };
        vr = vkQueuePresentKHR(q, &pi);
        if (vr < 0 && (stream.count || paced.hz || vr != VK_ERROR_OUT_OF_DATE_KHR)) {
            printf("device lost: present %d\n", vr);
            break;
        }
        if (stream.count) {
            const LONGLONG active = ticks() - frame_start;
            if (stream_this_frame)
                stream_frames[stream_frame_count++] = active;
            else
                quiet_frames[quiet_frame_count++] = active;

            if (active < budget) {
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)((budget - active) * us_per_tick * 10.0) - 1;
                if (!SetWaitableTimer(pace_timer, &due, 0, NULL, NULL, FALSE) ||
                    WaitForSingleObject(pace_timer, 1000) != WAIT_OBJECT_0) {
                    printf("[FAIL] frame pacing timer\n");
                    break;
                }
            }
        }
        if (!paced_frames_step(&paced, ++frame, frame_start)) {
            puts("[FAIL] frame pacing timer");
            break;
        }
    }
    const int paced_ok = paced_frames_finish(&paced);
    const VkResult idle = vkDeviceWaitIdle(dev);
    InterlockedExchange(&g_stop, 1);
    if (cap) {
        WaitForSingleObject(cap, INFINITE);
        CloseHandle(cap);
    }
    double secs = (GetTickCount64() - start) / 1000.0;
    printf("frames %u (%.1f fps, %d load clears, present mode %d, %u images)\n", frame, frame / secs, load, mode, nimg);
    if (wait_count)
        printf("vkWaitForFences: count=%u mean_us=%.1f max_us=%.1f\n", wait_count,
               wait_ticks * 1e6 / frequency.QuadPart / wait_count, longest_wait * 1e6 / frequency.QuadPart);
    if (recreate > 0)
        printf("swapchain recreated %d times\n", recreated);
    if (cap) {
        printf("captures %ld: red %ld, blue %ld, mixed %ld, mostly-other %ld\n", g_captures, g_red, g_blue, g_mixed,
               g_other);
        printf("[%s] mixed-frame captures: %ld of %ld\n", g_mixed ? "FAIL" : "PASS", g_mixed, g_captures);
    }
    if (stream.count) {
        printf("Streaming allocations=%u uploaded_mib=%.1f\n", stream.uploads,
               (double)stream.uploaded_bytes / (1024 * 1024));
        print_frame_times("Streaming frames", stream_frames, stream_frame_count, budget, us_per_tick);
        print_frame_times("Quiet frames", quiet_frames, quiet_frame_count, budget, us_per_tick);
        CloseHandle(pace_timer);
        free(stream_frames);
        free(quiet_frames);
        if (idle != VK_SUCCESS || frame != target_frames || !stream_frame_count || !g_captures) {
            printf("[FAIL] streaming did not complete the workload (queue status %d)\n", idle);
            return 1;
        }
        for (unsigned slot = 0; slot < STREAM_SLOTS; ++slot) {
            for (uint32_t i = 0; i < stream.count; ++i) {
                vkDestroyImage(dev, stream.textures[slot][i].image, NULL);
                vkFreeMemory(dev, stream.textures[slot][i].memory, NULL);
            }
        }
        vkDestroyBuffer(dev, stream.staging, NULL);
        vkFreeMemory(dev, stream.staging_memory, NULL);
    }
    for (uint32_t i = 0; i < done_count; ++i)
        vkDestroySemaphore(dev, done[i], NULL);
    for (uint32_t i = 0; i < 2; ++i) {
        vkDestroySemaphore(dev, acq[i], NULL);
        vkDestroyFence(dev, fences[i], NULL);
    }
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyImage(dev, loadimg, NULL);
    vkFreeMemory(dev, loadmem, NULL);
    vkDestroySwapchainKHR(dev, sc, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroySurfaceKHR(inst, surf, NULL);
    vkDestroyInstance(inst, NULL);
    return !paced_ok || (paced.hz && idle != VK_SUCCESS) ? 1 : g_mixed ? 2 : 0;
}
