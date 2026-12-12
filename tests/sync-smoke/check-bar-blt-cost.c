/* SPDX-License-Identifier: MIT */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <d3d9.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct d3d9on12_args {
    BOOL enable;
    IUnknown *device;
    IUnknown *queues[2];
    UINT queue_count;
    UINT node_mask;
} d3d9on12_args;

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp)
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

static LONGLONG ticks(void)
{
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    return qpc.QuadPart;
}

static UINT64 cpu_time(void)
{
    FILETIME born, exit, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &born, &exit, &kernel, &user);
    return ((UINT64)kernel.dwHighDateTime << 32) + kernel.dwLowDateTime +
           ((UINT64)user.dwHighDateTime << 32) + user.dwLowDateTime;
}

static int compare_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static COLORREF visible_pixel(UINT x, UINT y)
{
    COLORREF pixel = CLR_INVALID;
    HDC screen = GetDC(NULL);
    if (screen) {
        pixel = GetPixel(screen, x, y);
        ReleaseDC(NULL, screen);
    }
    return pixel;
}

static BOOL lost_device(HRESULT hr)
{
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == D3DERR_DEVICELOST ||
           hr == D3DERR_DEVICENOTRESET || hr == D3DERR_DEVICEREMOVED;
}

int main(int argc, char **argv)
{
    const BOOL rgb10 = argc == 4 && (!strcmp(argv[3], "rgb10") || !strcmp(argv[3], "rgb10-resize"));
    const BOOL resize = argc == 4 && (!strcmp(argv[3], "resize") || !strcmp(argv[3], "rgb10-resize"));
    const BOOL active = argc == 4 && !strcmp(argv[3], "active");
    const BOOL rgba = argc == 4 && !strcmp(argv[3], "rgba");
    const BOOL rgba_srgb = argc == 4 && !strcmp(argv[3], "rgba-srgb");
    const BOOL bgra_srgb = argc == 4 && !strcmp(argv[3], "bgra-srgb");
    const BOOL bgrx_srgb = argc == 4 && !strcmp(argv[3], "bgrx-srgb");
    const BOOL srgb = rgba_srgb || bgra_srgb || bgrx_srgb;
    const BOOL valid_args = argc == 3 || resize || active || rgba || rgb10 || srgb;
    const BOOL on12 = valid_args && !strcmp(argv[1], "9on12");
    const BOOL use11 = valid_args && !strcmp(argv[1], "11");
    const BOOL uhd = valid_args && !strcmp(argv[2], "4k");
    if ((!on12 && !use11) || ((rgba || srgb) && !use11) || (!uhd && strcmp(argv[2], "1080p"))) {
        puts("Usage: Check-BarBltCost 11|9on12 1080p|4k [resize|active|rgba|rgba-srgb|bgra-srgb|bgrx-srgb|rgb10|rgb10-resize]");
        return 2;
    }

    enum { hz = 60, warmup = 30, frames = 180 };
    static const UINT resize_sizes[][2] = {
        {1920,1080}, {1937,1093}, {1971,1125}, {2048,1280}, {2071,1291}, {1280,720}
    };
    enum { resize_frames = 60 };
    UINT width = active ? 960 : uhd ? 3840 : 1920;
    UINT height = active ? 540 : uhd ? 2160 : 1080;
    const int left = active && on12 ? 976 : 0;
    const HINSTANCE instance = GetModuleHandleW(NULL);
    const WNDCLASSW wc = {.lpfnWndProc = window_proc, .hInstance = instance, .lpszClassName = L"VgpuBarCost"};
    SetProcessDPIAware();
    if (!RegisterClassW(&wc))
        return 1;
    HWND window = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"vgpu legacy BLT timing",
                                 WS_POPUP, left, 0, width, height, NULL, NULL, instance, NULL);
    if (!window)
        return 1;

    ID3D11Device *device11 = NULL;
    ID3D11DeviceContext *context = NULL;
    IDXGISwapChain *swapchain = NULL;
    ID3D11Texture2D *texture = NULL;
    ID3D11RenderTargetView *target = NULL;
    IDirect3D9 *d3d9 = NULL;
    IDirect3DDevice9 *device9 = NULL;
    IDirect3DSwapChain9 *swapchain9 = NULL;
    D3DPRESENT_PARAMETERS params = {
        .BackBufferWidth = width, .BackBufferHeight = height, .BackBufferFormat = rgb10 ? D3DFMT_A2B10G10R10 : D3DFMT_X8R8G8B8,
        .BackBufferCount = 1, .SwapEffect = D3DSWAPEFFECT_DISCARD, .hDeviceWindow = window,
        .Windowed = TRUE, .PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE,
    };
    HRESULT hr = E_FAIL;
    int result = 1;
    BOOL timer = FALSE;
    if (use11) {
        const DXGI_FORMAT format = rgb10 ? DXGI_FORMAT_R10G10B10A2_UNORM :
                                   rgba_srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB :
                                   bgra_srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB :
                                   bgrx_srgb ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB :
                                   rgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        const DXGI_SWAP_CHAIN_DESC desc = {
            .BufferDesc = {.Width = width, .Height = height, .Format = format},
            .SampleDesc.Count = 1, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 1,
            .OutputWindow = window, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_DISCARD,
        };
        hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
             NULL, 0, D3D11_SDK_VERSION, &desc, &swapchain, &device11, NULL, &context);
        if (FAILED(hr))
            printf("D3D11CreateDeviceAndSwapChain fmt=%u hr=0x%08lx\n", format, (unsigned long)hr);
        if (bgrx_srgb && (hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED || hr == DXGI_ERROR_INVALID_CALL)) {
            ID3D11Device *probe = NULL;
            UINT support = 0;
            HRESULT caps = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                              NULL, 0, D3D11_SDK_VERSION, &probe, NULL, NULL);
            if (SUCCEEDED(caps)) {
                caps = ID3D11Device_CheckFormatSupport(probe, format, &support);
                ID3D11Device_Release(probe);
            }
            printf("CheckFormatSupport hr=0x%08lx flags=0x%x\n", (unsigned long)caps, support);
            if (SUCCEEDED(caps) && !(support & D3D11_FORMAT_SUPPORT_DISPLAY)) {
                puts("SKIP: BGRX sRGB lacks display support");
                result = 77;
                goto done;
            }
        }
        if (SUCCEEDED(hr))
            hr = IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void **)&texture);
        if (SUCCEEDED(hr)) {
            hr = ID3D11Device_CreateRenderTargetView(device11, (ID3D11Resource *)texture, NULL, &target);
            if (FAILED(hr))
                printf("CreateRenderTargetView fmt=%u hr=0x%08lx\n", format, (unsigned long)hr);
        } else if (swapchain) {
            printf("GetBuffer fmt=%u hr=0x%08lx\n", format, (unsigned long)hr);
        }
    } else {
        typedef IDirect3D9 *(WINAPI *create_on12_fn)(UINT, d3d9on12_args *, UINT);
        const HMODULE module = LoadLibraryW(L"d3d9.dll");
        const create_on12_fn create = module ? (void *)GetProcAddress(module, "Direct3DCreate9On12") : NULL;
        d3d9on12_args options = {.enable = TRUE};
        d3d9 = create ? create(D3D_SDK_VERSION, &options, 1) : NULL;
        if (d3d9 && rgb10) {
            D3DDISPLAYMODE mode;
            if (SUCCEEDED(IDirect3D9_GetAdapterDisplayMode(d3d9, D3DADAPTER_DEFAULT, &mode)) &&
                IDirect3D9_CheckDeviceType(d3d9, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, mode.Format,
                                           params.BackBufferFormat, TRUE) == D3DERR_NOTAVAILABLE) {
                puts("SKIP: windowed D3D9On12 A2B10G10R10 unavailable");
                result = 77;
                goto done;
            }
        }
        if (d3d9)
            hr = IDirect3D9_CreateDevice(d3d9, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                        D3DCREATE_HARDWARE_VERTEXPROCESSING, &params, &device9);
    }
    printf("Create %s legacy swapchain: 0x%08lx. Buffer=%ux%u desktop=%dx%d\n",
           argv[1], (unsigned long)hr, width, height, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    if (FAILED(hr))
        goto done;

    ShowWindow(window, SW_SHOWNORMAL);
    timer = timeBeginPeriod(1) == TIMERR_NOERROR;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const LONGLONG start = ticks();
    LONGLONG measure_begin = 0;
    UINT64 cpu_begin = 0;
    double durations[frames], total = 0.0;
    BOOL saw_red = FALSE, saw_blue = FALSE, all_sizes = TRUE, saw_mid = FALSE;
    const UINT total_frames = active ? hz * 60 : resize ? ARRAYSIZE(resize_sizes) * resize_frames : warmup + frames;
    for (UINT i = 0; i < total_frames; ++i) {
        if (resize && i && i % resize_frames == 0) {
            width = resize_sizes[i / resize_frames][0];
            height = resize_sizes[i / resize_frames][1];
            SetWindowPos(window, NULL, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            if (use11) {
                ID3D11RenderTargetView_Release(target);
                ID3D11Texture2D_Release(texture);
                target = NULL;
                texture = NULL;
                hr = IDXGISwapChain_ResizeBuffers(swapchain, 0, width, height, DXGI_FORMAT_UNKNOWN, 0);
                if (SUCCEEDED(hr))
                    hr = IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void **)&texture);
                if (SUCCEEDED(hr))
                    hr = ID3D11Device_CreateRenderTargetView(device11, (ID3D11Resource *)texture, NULL, &target);
            } else {
                D3DPRESENT_PARAMETERS next = params;
                next.BackBufferWidth = width;
                next.BackBufferHeight = height;
                IDirect3DSwapChain9 *replacement = NULL;
                IDirect3DSurface9 *surface = NULL;
                hr = IDirect3DDevice9_CreateAdditionalSwapChain(device9, &next, &replacement);
                if (SUCCEEDED(hr))
                    hr = IDirect3DSwapChain9_GetBackBuffer(replacement, 0, D3DBACKBUFFER_TYPE_MONO, &surface);
                if (SUCCEEDED(hr))
                    hr = IDirect3DDevice9_SetRenderTarget(device9, 0, surface);
                if (surface) IDirect3DSurface9_Release(surface);
                if (swapchain9) IDirect3DSwapChain9_Release(swapchain9);
                swapchain9 = replacement;
            }
            if (FAILED(hr))
                goto done;
            saw_red = saw_blue = FALSE;
        }
        const LONGLONG deadline = start + (LONGLONG)i * frequency.QuadPart / hz;
        while (ticks() < deadline)
            Sleep(1);
        MSG message;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE))
            DispatchMessageW(&message);
        if (i == warmup) {
            measure_begin = ticks();
            cpu_begin = cpu_time();
        }
        const BOOL red = (i / 30) % 2 == 0;
        const BOOL mid = (rgb10 || rgba || srgb) && !resize && (i / 30) % 3 == 2;
        if (use11) {
            const float clear[4] = {mid ? 0.25f : red ? 1.0f : 0.0f, mid ? 0.5f : 0.0f,
                                    mid ? 0.75f : red ? 0.0f : 1.0f, 1.0f};
            ID3D11DeviceContext_ClearRenderTargetView(context, target, clear);
        } else {
            hr = IDirect3DDevice9_Clear(device9, 0, NULL, D3DCLEAR_TARGET,
                                       mid ? D3DCOLOR_XRGB(64, 128, 191) : D3DCOLOR_XRGB(red ? 255 : 0, 0, red ? 0 : 255), 1.0f, 0);
            if (FAILED(hr))
                goto done;
        }
        const LONGLONG before = ticks();
        hr = use11 ? IDXGISwapChain_Present(swapchain, 0, 0) :
             swapchain9 ? IDirect3DSwapChain9_Present(swapchain9, NULL, NULL, NULL, NULL, 0) :
             IDirect3DDevice9_Present(device9, NULL, NULL, NULL, NULL);
        const LONGLONG after = ticks();
        if (FAILED(hr))
            goto done;
        if (active && i == 20) {
            puts("Active BAR workload ready");
            fflush(stdout);
        }
        if (!active && !resize && i >= warmup) {
            const double ms = (after - before) * 1000.0 / frequency.QuadPart;
            durations[i - warmup] = ms;
            total += ms;
        }
        if (!active && i % 10 == 5) {
            const COLORREF upper = visible_pixel(width / 4, height / 4);
            const COLORREF lower = resize ? visible_pixel(width * 3 / 4, height * 3 / 4) : upper;
            if (upper != CLR_INVALID && lower != CLR_INVALID) {
                if (mid && i == 75)
                    printf("Midtone sample=%06lx\n", (unsigned long)upper);
                if (mid && abs((int)GetRValue(upper) - (srgb ? 137 : 64)) <= 2 && abs((int)GetGValue(upper) - (srgb ? 188 : 128)) <= 2 &&
                    abs((int)GetBValue(upper) - (srgb ? 225 : 191)) <= 2)
                    saw_mid = TRUE;
                saw_red |= GetRValue(upper) >= 240 && GetBValue(upper) <= 15 &&
                           GetRValue(lower) >= 240 && GetBValue(lower) <= 15;
                saw_blue |= GetBValue(upper) >= 240 && GetRValue(upper) <= 15 &&
                            GetBValue(lower) >= 240 && GetRValue(lower) <= 15;
            }
            if (resize) {
                printf("Resize sample frame=%u size=%ux%u expected=%s upper=%06lx lower=%06lx\n",
                       i, width, height, red ? "red" : "blue", (unsigned long)upper, (unsigned long)lower);
            }
        }
        if (resize && i % resize_frames == resize_frames - 1) {
            printf("Resize size=%ux%u VisibleRed=%u VisibleBlue=%u\n", width, height, saw_red, saw_blue);
            all_sizes = all_sizes && saw_red && saw_blue;
        }
    }
    if (active) {
        puts("Active workload did not observe device loss.");
        goto done;
    }
    if (resize) {
        result = !all_sizes;
        goto done;
    }
    const double elapsed = (ticks() - measure_begin) / (double)frequency.QuadPart;
    const double cpu_ms = (cpu_time() - cpu_begin) / 10000.0;
    qsort(durations, frames, sizeof(durations[0]), compare_double);
    printf("Frames=%u FPS=%.2f ProcessCpuMs=%.2f PresentMeanMs=%.3f PresentP95Ms=%.3f "
           "VisibleRed=%u VisibleBlue=%u\n", frames, frames / elapsed, cpu_ms, total / frames,
           durations[frames * 95 / 100 - 1], saw_red, saw_blue);
    if (rgb10 || srgb || rgba)
        printf("MidtonePass=%u\n", saw_mid);
    result = !saw_red || !saw_blue || ((rgb10 || srgb || rgba) && !saw_mid);

done:
    if (active && lost_device(hr))
        result = 3;
    if (result != 77 && FAILED(hr))
        printf("Graphics error 0x%08lx\n", (unsigned long)hr);
    if (timer) timeEndPeriod(1);
    if (target) ID3D11RenderTargetView_Release(target);
    if (texture) ID3D11Texture2D_Release(texture);
    if (context) ID3D11DeviceContext_Release(context);
    if (swapchain) IDXGISwapChain_Release(swapchain);
    if (device11) ID3D11Device_Release(device11);
    if (swapchain9) IDirect3DSwapChain9_Release(swapchain9);
    if (device9) IDirect3DDevice9_Release(device9);
    if (d3d9) IDirect3D9_Release(d3d9);
    DestroyWindow(window);
    return result;
}
