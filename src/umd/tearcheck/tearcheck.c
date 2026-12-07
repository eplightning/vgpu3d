/*
 * tearcheck - detects frames that mix two app frames in the desktop composition.  A flip-model D3D11
 * swap chain (3 buffers, like games use) shows full-window solid red and blue on alternate frames,
 * each drawn with a deliberately heavy pixel shader; a capture thread BitBlts the window's client area
 * from the screen (DWM's composed output) every ~10 ms and counts captures that contain both colours.
 * Any such capture means DWM composed a buffer the app was still rendering, or one the app had already
 * started overwriting with the next frame.  The first mixed captures are saved as tearcheck-N.bmp.
 * Usage: tearcheck [seconds [shader_loops [sync_interval [buffers [blt]]]]]   (default 20 400 0 3 0)
 * blt=1: legacy blt-model swap chain (DXGI_SWAP_EFFECT_DISCARD, 1 buffer) instead of flip-discard.
 * A 6th argument fs: 0 window, 1 borderless fullscreen window, 2 exclusive fullscreen.
 * An optional Hz argument after fs enables fixed-frame pacing. An optional DLL path selects DXVK.
 * Build: build/build_tests.sh.
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "paced_frames.h"

static const char *shader_src =
    "cbuffer C : register(b0) { float4 col; uint loops; uint3 pad; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target {\n"
    "  float a = pos.x * 0.001 + pos.y * 0.002;\n"
    "  [loop] for (uint i = 0; i < loops; i++) a = frac(sin(a * 12.9898 + i) * 43758.5453);\n"
    "  return col + a * 1e-6; }\n";

typedef HRESULT(WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR,
                                         LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static HWND g_hwnd;
static volatile LONG g_stop, g_frames_shown;
static LONG g_captures, g_mixed, g_red, g_blue, g_other;
static LONG g_capture_target;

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
    Sleep(1500); /* let the window appear and the chain fill */
    int saved = 0;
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
        g_captures++;
        g_other += other > n / 2;
        if (red > n / 33 && blue > n / 33) {
            g_mixed++;
            if (!g_capture_target && saved < 5) {
                char name[32];
                snprintf(name, sizeof(name), "tearcheck-%d.bmp", ++saved);
                save_bmp(name, &bi, bits, w * h * 4);
            }
        } else if (red >= blue) {
            g_red++;
        } else {
            g_blue++;
        }
        if (g_capture_target && g_captures - g_other >= g_capture_target)
            InterlockedExchange(&g_stop, 1);
        else
            Sleep(10);
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return 0;
}

int
main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    UINT loops = argc > 2 ? (UINT)atoi(argv[2]) : 400;
    UINT interval = argc > 3 ? (UINT)atoi(argv[3]) : 0;
    UINT buffers = argc > 4 ? (UINT)atoi(argv[4]) : 3;
    int blt = argc > 5 ? atoi(argv[5]) : 0;
    int fs = argc > 6 ? atoi(argv[6]) : 0;
    const int target_hz = argc > 7 ? atoi(argv[7]) : 0;
    char stress_option[2];
    const BOOL blt_pressure =
        GetEnvironmentVariableA("VGPU_TEARCHECK_BLT_PRESSURE", stress_option, ARRAYSIZE(stress_option)) == 1 &&
        stress_option[0] == '1';
    if (blt_pressure) {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (!blt || target_hz) {
            puts("[FAIL] BLT pressure requires a legacy BLT swap chain without an application frame cap");
            return 1;
        }
    }
    char target[12];
    const DWORD target_len = GetEnvironmentVariableA("VGPU_TEARCHECK_COUNTS_ONLY", target, sizeof(target));
    if (target_len && target_len < sizeof(target)) {
        char *last;
        const long count = strtol(target, &last, 10);
        if (!*last && count >= 100 && count <= 100000)
            g_capture_target = count;
    }
    unsigned flushes_per_frame = 0;
    char flushes[8];
    const DWORD flush_len = GetEnvironmentVariableA("VGPU_TEARCHECK_FLUSHES", flushes, sizeof(flushes));
    if (flush_len) {
        char suffix;
        if (flush_len >= sizeof(flushes) || sscanf(flushes, "%u%c", &flushes_per_frame, &suffix) != 1 ||
            flushes_per_frame > 100) {
            puts("[FAIL] VGPU_TEARCHECK_FLUSHES must be between 0 and 100");
            return 1;
        }
        printf("Extra flushes per frame: %u\n", flushes_per_frame);
    }
    SetProcessDPIAware();

    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "tearcheck";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    if (fs)
        g_hwnd = CreateWindowA("tearcheck", "tearcheck (D3D11)", WS_POPUP | WS_VISIBLE, 0, 0, GetSystemMetrics(SM_CXSCREEN),
                               GetSystemMetrics(SM_CYSCREEN), NULL, NULL, wc.hInstance, NULL);
    else {
        const RECT rect = tearcheck_window_rect();
        g_hwnd = CreateWindowA("tearcheck", "tearcheck (D3D11)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                               NULL, NULL, wc.hInstance, NULL);
    }
    SetForegroundWindow(g_hwnd);

    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    typedef HRESULT (WINAPI *CreateDeviceFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
        const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
    CreateDeviceFn create_device = D3D11CreateDevice;
    HMODULE dxvk = NULL;
    const char *dxvk_path = argc > 8 ? argv[8] : NULL;
    if (dxvk_path) {
        dxvk = LoadLibraryExA(dxvk_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!paced_show_module(dxvk, "DXVK D3D11"))
            return 1;
        create_device = (CreateDeviceFn)(void *)GetProcAddress(dxvk, "D3D11CreateDevice");
    }
    if (!create_device || FAILED(create_device(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                               D3D11_SDK_VERSION, &dev, NULL, &ctx))) {
        printf("[FAIL] D3D11CreateDevice\n");
        return 1;
    }
    if (target_hz && !paced_show_venus())
        return 1;
    IDXGIDevice *xdev;
    if (blt_pressure) {
        IDXGIDevice1 *latency_device = NULL;
        HRESULT hr = ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice1, (void **)&latency_device);
        if (SUCCEEDED(hr)) {
            hr = IDXGIDevice1_SetMaximumFrameLatency(latency_device, 1);
            IDXGIDevice1_Release(latency_device);
        }
        if (FAILED(hr)) {
            printf("[FAIL] BLT maximum frame latency: 0x%08lx\n", (unsigned long)hr);
            return 1;
        }
        puts("BLT maximum frame latency=1");
    }
    IDXGIAdapter *ad;
    IDXGIFactory2 *fac;
    ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&xdev);
    IDXGIDevice_GetAdapter(xdev, &ad);
    IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&fac);
    DXGI_SWAP_CHAIN_DESC1 sd = { 0 };
    char size[32];
    DWORD size_len = GetEnvironmentVariableA("VGPU_TEARCHECK_BUFFER_SIZE", size, sizeof(size));
    if (size_len) {
        char suffix;
        if (size_len >= sizeof(size) || sscanf(size, "%ux%u%c", &sd.Width, &sd.Height, &suffix) != 2 ||
            !sd.Width || !sd.Height || sd.Width > 16384 || sd.Height > 16384) {
            puts("[FAIL] VGPU_TEARCHECK_BUFFER_SIZE must be WIDTHxHEIGHT");
            return 1;
        }
        printf("back buffer %ux%u\n", sd.Width, sd.Height);
    }
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = blt ? 1 : buffers;
    sd.SwapEffect = blt ? DXGI_SWAP_EFFECT_DISCARD : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    char waitable_override[2];
    const BOOL waitable =
        GetEnvironmentVariableA("VGPU_TEARCHECK_WAITABLE", waitable_override, ARRAYSIZE(waitable_override)) == 1 &&
        waitable_override[0] == '1';
    if (waitable) {
        if (blt || fs == 2) {
            puts("[FAIL] waitable pacing requires a windowed flip swap chain");
            return 1;
        }
        sd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    }
    IDXGISwapChain1 *sc;
    if (FAILED(IDXGIFactory2_CreateSwapChainForHwnd(fac, (IUnknown *)dev, g_hwnd, &sd, NULL, NULL, &sc))) {
        printf("[FAIL] CreateSwapChainForHwnd\n");
        return 1;
    }

    HANDLE frame_ready = NULL;
    if (waitable) {
        IDXGISwapChain2 *sc2 = NULL;
        HRESULT hr = IDXGISwapChain1_QueryInterface(sc, &IID_IDXGISwapChain2, (void **)&sc2);
        if (SUCCEEDED(hr)) {
            hr = IDXGISwapChain2_SetMaximumFrameLatency(sc2, 1);
            if (SUCCEEDED(hr))
                frame_ready = IDXGISwapChain2_GetFrameLatencyWaitableObject(sc2);
            IDXGISwapChain2_Release(sc2);
        }
        if (!frame_ready) {
            printf("[FAIL] waitable swap chain: 0x%08lx\n", (unsigned long)hr);
            return 1;
        }
        puts("waitable swap chain: maximum frame latency 1");
    }

    if (fs == 2) {
        HRESULT hr = E_FAIL;
        for (int tries = 0; tries < 50; tries++) {
            SetForegroundWindow(g_hwnd);
            hr = IDXGISwapChain1_SetFullscreenState(sc, TRUE, NULL);
            if (hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
                break;
            Sleep(200);
        }
        printf("SetFullscreenState hr=0x%08lx\n", hr);
        IDXGISwapChain1_ResizeBuffers(sc, 0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
    }

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    ID3DBlob *vsb = NULL, *psb = NULL;
    if (!compile ||
        FAILED(compile(shader_src, strlen(shader_src), "tearcheck", NULL, NULL, "vs", "vs_5_0", 0, 0, &vsb, NULL)) ||
        FAILED(compile(shader_src, strlen(shader_src), "tearcheck", NULL, NULL, "ps", "ps_5_0", 0, 0, &psb, NULL))) {
        printf("[FAIL] shader compile\n");
        return 1;
    }
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &vs);
    ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &ps);
    D3D11_BUFFER_DESC bd = { 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
    ID3D11Buffer *cb;
    ID3D11Device_CreateBuffer(dev, &bd, NULL, &cb);

    char idle_shared[2];
    const BOOL keep_idle_shared = GetEnvironmentVariableA("VGPU_TEARCHECK_IDLE_SHARED", idle_shared,
                                                           sizeof(idle_shared)) == 1 && idle_shared[0] == '1';
    ID3D11Texture2D *idle_texture = NULL;
    if (keep_idle_shared) {
        const D3D11_TEXTURE2D_DESC idle = {
            .Width = 32,
            .Height = 32,
            .MipLevels = 1,
            .ArraySize = 1,
            .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
            .SampleDesc.Count = 1,
            .Usage = D3D11_USAGE_DEFAULT,
            .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
            .MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX,
        };
        HRESULT hr = ID3D11Device_CreateTexture2D(dev, &idle, NULL, &idle_texture);
        if (FAILED(hr)) {
            printf("[FAIL] idle shared texture 0x%08lx\n", (unsigned long)hr);
            return 1;
        }
        puts("Idle shared keyed texture created");
    }
    ID3D11RenderTargetView *flush_view = NULL;
    if (flushes_per_frame) {
        const D3D11_TEXTURE2D_DESC scratch = {
            .Width = 32,
            .Height = 32,
            .MipLevels = 1,
            .ArraySize = 1,
            .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
            .SampleDesc.Count = 1,
            .Usage = D3D11_USAGE_DEFAULT,
            .BindFlags = D3D11_BIND_RENDER_TARGET,
        };
        ID3D11Texture2D *texture = NULL;
        HRESULT hr = ID3D11Device_CreateTexture2D(dev, &scratch, NULL, &texture);
        if (SUCCEEDED(hr)) {
            hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)texture, NULL, &flush_view);
            ID3D11Texture2D_Release(texture);
        }
        if (FAILED(hr)) {
            printf("[FAIL] flush render target 0x%08lx\n", (unsigned long)hr);
            return 1;
        }
    }

    struct paced_frames paced = { .capture_mode = g_capture_target != 0 };
    if (!paced_frames_init(&paced, seconds, target_hz))
        return 1;
    char no_capture[2];
    const BOOL skip_capture =
        GetEnvironmentVariableA("VGPU_TEARCHECK_NO_CAPTURE", no_capture, sizeof(no_capture)) == 1 &&
        no_capture[0] == '1';
    HANDLE cap = !skip_capture && (!paced.hz || paced.capture_mode)
        ? CreateThread(NULL, 0, capture_thread, NULL, 0, NULL) : NULL;
    const ULONGLONG start = GetTickCount64(), end = start + (ULONGLONG)seconds * 1000;
    UINT frame = 0;
    UINT blocked_presents = 0;
    LARGE_INTEGER present_frequency;
    if (blt_pressure)
        QueryPerformanceFrequency(&present_frequency);
    UINT waits = 0;
    LONGLONG wait_ticks = 0;
    LARGE_INTEGER wait_frequency;
    if (waitable)
        QueryPerformanceFrequency(&wait_frequency);
    MSG msg;
    while (!g_stop && (paced.hz ? frame < paced.target + paced.warmup : GetTickCount64() < end)) {
        if (waitable) {
            const LONGLONG wait_start = paced_ticks();
            const DWORD result = WaitForSingleObject(frame_ready, 2000);
            if (result != WAIT_OBJECT_0) {
                printf("[FAIL] frame latency wait: 0x%08lx\n", (unsigned long)result);
                return 1;
            }
            wait_ticks += paced_ticks() - wait_start;
            ++waits;
        }
        const LONGLONG frame_start = paced.hz ? paced_ticks() : 0;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        for (unsigned i = 0; !keep_idle_shared && i < flushes_per_frame; ++i) {
            const float clear[] = { (float)((frame + i) & 1), 0.0f, 0.0f, 1.0f };
            ID3D11DeviceContext_ClearRenderTargetView(ctx, flush_view, clear);
            ID3D11DeviceContext_Flush(ctx);
        }
        /* adapter restarts (driver updates) remove the device; stop cleanly */
        ID3D11Texture2D *bb = NULL;
        ID3D11RenderTargetView *rtv = NULL;
        HRESULT hr = IDXGISwapChain1_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
        if (SUCCEEDED(hr))
            hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv);
        if (FAILED(hr)) {
            printf("device lost: 0x%08lx (removed reason 0x%08lx)\n", (unsigned long)hr,
                   (unsigned long)ID3D11Device_GetDeviceRemovedReason(dev));
            if (bb)
                ID3D11Texture2D_Release(bb);
            break;
        }
        D3D11_TEXTURE2D_DESC td;
        ID3D11Texture2D_GetDesc(bb, &td);
        struct { float col[4]; UINT loops, pad[3]; } c = { { (frame & 1) ? 0.f : 1.f, 0.f, (frame & 1) ? 1.f : 0.f, 1.f },
                                                          loops };
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)cb, 0, NULL, &c, 0, 0);
        D3D11_VIEWPORT vp = { 0, 0, (float)td.Width, (float)td.Height, 0, 1 };
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb);
        if (keep_idle_shared && flush_view) {
            const D3D11_VIEWPORT scratch_viewport = { 0, 0, 32, 32, 0, 1 };
            ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &flush_view, NULL);
            ID3D11DeviceContext_RSSetViewports(ctx, 1, &scratch_viewport);
            for (unsigned i = 0; i < flushes_per_frame; ++i) {
                ID3D11DeviceContext_Draw(ctx, 3, 0);
                ID3D11DeviceContext_Flush(ctx);
            }
            ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
            ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        }
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        ID3D11RenderTargetView_Release(rtv);
        ID3D11Texture2D_Release(bb);
        if (blt_pressure)
            ID3D11DeviceContext_Flush(ctx);
        const LONGLONG present_start = blt_pressure ? paced_ticks() : 0;
        hr = IDXGISwapChain1_Present(sc, interval, 0);
        if (blt_pressure) {
            if (paced_ticks() - present_start >= present_frequency.QuadPart / 1000)
                ++blocked_presents;
            if (hr != S_OK) {
                printf("[FAIL] BLT Present frame=%u hr=0x%08lx\n", frame, (unsigned long)hr);
                return 1;
            }
            if ((frame + 1) % 120 == 0)
                printf("BLT progress frames=%u presents_over_1ms=%u\n", frame + 1, blocked_presents);
        }
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
            (paced.hz && hr != S_OK)) {
            printf("device lost at present: 0x%08lx (removed reason 0x%08lx)\n", (unsigned long)hr,
                   (unsigned long)ID3D11Device_GetDeviceRemovedReason(dev));
            break;
        }
        if (!paced_frames_step(&paced, ++frame, frame_start)) {
            puts("[FAIL] frame pacing timer");
            break;
        }
    }
    if (paced.capture_mode && g_stop)
        paced.target = paced.count;
    const int paced_ok = paced_frames_finish(&paced);
    if (fs == 2)
        IDXGISwapChain1_SetFullscreenState(sc, FALSE, NULL);
    InterlockedExchange(&g_stop, 1);
    if (cap) {
        WaitForSingleObject(cap, INFINITE);
        CloseHandle(cap);
    }
    double secs = (GetTickCount64() - start) / 1000.0;
    printf("frames %u (%.1f fps, %u shader loops, interval %u, %u buffers, %s)\n", frame, frame / secs, loops, interval,
           buffers, blt ? "blt model" : "flip model");
    printf("fs %d\n", fs);
    if (waits)
        printf("Frame readiness: waits=%u mean_ms=%.3f\n", waits,
               (1000.0 * wait_ticks) / (wait_frequency.QuadPart * (double)waits));
    if (frame_ready)
        CloseHandle(frame_ready);
    if (cap) {
        printf("captures %ld: red %ld, blue %ld, mixed %ld, mostly-other %ld\n", g_captures, g_red, g_blue,
               g_mixed, g_other);
        printf("[%s] mixed-frame captures: %ld of %ld\n", g_mixed ? "FAIL" : "PASS", g_mixed, g_captures);
    }
    if (blt_pressure)
        printf("BLT pressure frames=%u presents_over_1ms=%u\n", frame, blocked_presents);
    if ((paced.hz || blt_pressure) && FAILED(ID3D11Device_GetDeviceRemovedReason(dev))) {
        puts("[FAIL] D3D11 device was removed");
        return 1;
    }
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11DeviceContext_Flush(ctx);
    if (flush_view)
        ID3D11RenderTargetView_Release(flush_view);
    if (idle_texture)
        ID3D11Texture2D_Release(idle_texture);
    ID3D11Buffer_Release(cb);
    ID3D11VertexShader_Release(vs);
    ID3D11PixelShader_Release(ps);
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    IDXGISwapChain1_Release(sc);
    IDXGIFactory2_Release(fac);
    IDXGIAdapter_Release(ad);
    IDXGIDevice_Release(xdev);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    FreeLibrary(dc);
    if (dxvk)
        FreeLibrary(dxvk);
    return !paced_ok ? 1 : g_mixed ? 2 : 0;
}
