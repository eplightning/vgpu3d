/* SPDX-License-Identifier: MIT */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include "../../src/umd3d/vgpu_blt_convert.h"
#include "../../src/umd3d/vgpu_blt_convert_d3d12.h"
#include "../../src/umd3d/vgpu_blt_pixels.h"

#ifdef _WIN64
#define CORE L"vkd3d_d3d12core.dll"
#define DXGI L"dxvk_dxgi.dll"
#else
#define CORE L"vkd3d32_d3d12core.dll"
#define DXGI L"dxvk32_dxgi.dll"
#endif

typedef struct factory factory;
struct factory {
    const struct {
        IUnknownVtbl base;
        void (STDMETHODCALLTYPE *unused[6])(void);
        HRESULT (STDMETHODCALLTYPE *create)(factory *, IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
    } *ops;
};

#define CHECK(expr) do { HRESULT r = (expr); if (FAILED(r)) { \
    printf("FAIL %s 0x%08lx\n", #expr, (unsigned long)r); return 1; } } while (0)

static HRESULT buffer(ID3D12Device *dev, UINT size, BOOL upload, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES heap = {.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK,
                                 .CreationNodeMask = 1, .VisibleNodeMask = 1};
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    return ID3D12Device_CreateCommittedResource(dev, &heap, 0, &desc,
        upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        NULL, &IID_ID3D12Resource, (void **)out);
}

enum { width = 1024, rows = 4, pitch = 4352, offset = 512, size = offset + pitch * rows };

static UINT input_pixel(UINT x, UINT y)
{
    return x | ((1023 - x) << 10) | (((x * 13) & 1023) << 20) | (y << 30);
}

static int verify_pixels(const BYTE *data)
{
    const char channels[] = "BGRA";
    const UINT shifts[] = {20, 10, 0, 30};
    UINT differences[4] = {0}, invalid = 0, max_delta = 0;
    int ramp[3][width];
    memset(ramp, 0xff, sizeof(ramp));
    for (UINT y = 0; y < rows; ++y) {
        for (UINT x = 0; x < width; ++x) {
            UINT pixel = input_pixel(x, y);
            BYTE expected[4];
            vgpu_r10g10b10a2_to_bgra8(expected, (const BYTE *)&pixel, 1);
            for (UINT c = 0; c < 4; ++c) {
                const UINT actual = data[offset + y * pitch + x * 4 + c];
                const UINT divisor = c == 3 ? 3 : 1023;
                const UINT value = (pixel >> shifts[c]) & divisor;
                /* Vulkan UNORM permits either adjacent integer, but an integral
                 * result (including every two-bit alpha) must be exact. */
                const UINT lo = value * 255 / divisor;
                const UINT hi = (value * 255 + divisor - 1) / divisor;
                const UINT delta = (UINT)abs((int)actual - expected[c]);
                if (delta)
                    ++differences[c];
                if (delta > max_delta)
                    max_delta = delta;
                if (actual < lo || actual > hi) {
                    if (invalid++ < 5)
                        printf("Invalid x=%u y=%u %c input=%u got=%u allowed=%u..%u\n",
                               x, y, channels[c], value, actual, lo, hi);
                }
                if (c < 3) {
                    if (ramp[c][value] >= 0 && ramp[c][value] != (int)actual)
                        ++invalid;
                    ramp[c][value] = (int)actual;
                }
            }
        }
    }
    UINT reversals = 0;
    for (UINT c = 0; c < 3; ++c)
        for (UINT v = 1; v < width; ++v)
            reversals += ramp[c][v] < ramp[c][v - 1];
    printf("Differences from nearest: B=%u G=%u R=%u A=%u max=%u\n",
           differences[0], differences[1], differences[2], differences[3], max_delta);
    printf("%s D3D12 RGB10 conversion: 4096 pixels, invalid or inconsistent=%u ramp reversals=%u\n",
           invalid || reversals ? "FAIL" : "PASS", invalid, reversals);
    return invalid || reversals;
}

static int verify_rgba(const BYTE *data)
{
    unsigned invalid = 0;
    for (UINT y = 0; y < rows; ++y) {
        for (UINT x = 0; x < width; ++x) {
            UINT input = input_pixel(x, y);
            const BYTE *out = data + offset + y * pitch + x * 4;
            if (out[0] != (BYTE)(input >> 16) || out[1] != (BYTE)(input >> 8) ||
                out[2] != (BYTE)input || out[3] != (BYTE)(input >> 24))
                ++invalid;
        }
    }
    printf("%s D3D12 RGBA swizzle: 4096 pixels, mismatches=%u\n", invalid ? "FAIL" : "PASS", invalid);
    return invalid != 0;
}

int main(int argc, char **argv)
{
    DXGI_FORMAT format = DXGI_FORMAT_R10G10B10A2_UNORM;
    if (argc == 2 && !strcmp(argv[1], "rgba"))
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (argc == 2 && !strcmp(argv[1], "rgba-srgb"))
        format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    else if (argc != 1)
        return 2;
    setbuf(stdout, NULL);
    ID3D12Device *outer, *device;
    CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&outer));
    HMODULE core = GetModuleHandleW(CORE), dxgi = GetModuleHandleW(DXGI);
    if (!core || !dxgi) {
        puts("Missing installed Triton dependencies");
        return 1;
    }
    HRESULT (WINAPI *get)(REFCLSID, REFIID, void **) = (void *)GetProcAddress(core, "D3D12GetInterface");
    HRESULT (WINAPI *create)(REFIID, void **) = (void *)GetProcAddress(dxgi, "CreateDXGIFactory1");
    if (!get || !create)
        return 1;
    static const GUID cls = {0x114863bf,0xc386,0x4aee,{0xb3,0x9d,0x8f,0x0b,0xbb,0x06,0x29,0x55}};
    static const GUID iid = {0x61f307d3,0xd34e,0x4e7c,{0x83,0x74,0x3b,0xa4,0xde,0x23,0xcc,0xcb}};
    factory *f;
    IDXGIFactory1 *dx;
    IDXGIAdapter1 *adapter;
    CHECK(create(&IID_IDXGIFactory1, (void **)&dx));
    CHECK(IDXGIFactory1_EnumAdapters1(dx, 0, &adapter));
    CHECK(get(&cls, &iid, (void **)&f));
    CHECK(f->ops->create(f, (IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device));

    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    D3D12_COMMAND_QUEUE_DESC qd = {0};
    CHECK(ID3D12Device_CreateCommandQueue(device, &qd, &IID_ID3D12CommandQueue, (void **)&queue));
    CHECK(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            &IID_ID3D12CommandAllocator, (void **)&allocator));
    CHECK(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
                                       &IID_ID3D12GraphicsCommandList, (void **)&list));
    CHECK(ID3D12Device_CreateFence(device, 0, 0, &IID_ID3D12Fence, (void **)&fence));
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!event)
        return 1;

    /* Export-only BAR readbacks lack a D3D12 CPU mapping. Use a mappable
     * readback to verify the same interop commands without a window. */
    ID3D12Resource *texture, *upload, *readback;
    CHECK(buffer(device, size, TRUE, &upload));
    CHECK(buffer(device, size, FALSE, &readback));
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1};
    D3D12_RESOURCE_DESC td = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = rows,
        .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1, .Format = format,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    CHECK(ID3D12Device_CreateCommittedResource(device, &heap, 0, &td, D3D12_RESOURCE_STATE_COPY_DEST,
                                              NULL, &IID_ID3D12Resource, (void **)&texture));
    BYTE *data;
    D3D12_RANGE empty = {0};
    CHECK(ID3D12Resource_Map(upload, 0, &empty, (void **)&data));
    for (UINT y = 0; y < rows; ++y) {
        UINT *src = (UINT *)(data + offset + y * pitch);
        for (UINT x = 0; x < width; ++x)
            src[x] = input_pixel(x, y);
    }
    ID3D12Resource_Unmap(upload, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION from = {.pResource = upload, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = {.Offset = offset, .Footprint = {td.Format, width, rows, 1, pitch}}};
    D3D12_TEXTURE_COPY_LOCATION to = {.pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    D3D12_RESOURCE_BARRIER transition = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {.pResource = texture, .StateBefore = D3D12_RESOURCE_STATE_COPY_DEST,
                       .StateAfter = D3D12_RESOURCE_STATE_PRESENT}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &transition);

    struct vgpu_blt_convert scratch = {0};
    struct vgpu_blt_convert_batch batch = {0};
    if (!vgpu_begin_blt_conversion(device, list, texture, readback, &scratch, &from.PlacedFootprint, &batch)) {
        puts("FAIL vgpu_begin_blt_conversion");
        return 1;
    }
    vgpu_blt_convert_record(&scratch, batch.cmd, batch.image, batch.layout, batch.buffer, batch.offset, pitch, width, rows);
    CHECK(batch.interop->lpVtbl->EndVkCommandBufferInterop(batch.interop, (ID3D12CommandList *)list));
    batch.interop->lpVtbl->Release(batch.interop);
    CHECK(ID3D12GraphicsCommandList_Close(list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(queue, fence, 1));
    CHECK(ID3D12Fence_SetEventOnCompletion(fence, 1, event));
    if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0 || ID3D12Fence_GetCompletedValue(fence) != 1) {
        puts("FAIL GPU completion");
        return 1;
    }
    CHECK(ID3D12Resource_Map(readback, 0, NULL, (void **)&data));
    const int result = format == DXGI_FORMAT_R10G10B10A2_UNORM ? verify_pixels(data) : verify_rgba(data);
    ID3D12Resource_Unmap(readback, 0, &empty);
    vgpu_blt_convert_destroy(&scratch);
    CloseHandle(event);
    ID3D12Fence_Release(fence);
    ID3D12GraphicsCommandList_Release(list);
    ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue);
    ID3D12Resource_Release(readback);
    ID3D12Resource_Release(upload);
    ID3D12Resource_Release(texture);
    ID3D12Device_Release(device);
    f->ops->base.Release((IUnknown *)f);
    IDXGIAdapter1_Release(adapter);
    IDXGIFactory1_Release(dx);
    ID3D12Device_Release(outer);
    return result;
}
