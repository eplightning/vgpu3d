/*
 * d3d9test - Direct3D 9 smoke test: creates a HAL device on the default adapter, clears the back
 * buffer to a known colour, reads it back with GetRenderTargetData and checks the pixel, then
 * presents for a few seconds.  Reports the adapter description D3D9 sees.
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>

typedef struct d3d9on12_args {
    BOOL enable;
    IUnknown *device;
    IUnknown *queues[2];
    UINT queue_count;
    UINT node_mask;
} d3d9on12_args;

static LRESULT CALLBACK
wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const BOOL on12 = argc >= 2 && !strcmp(argv[1], "--on12");
    const BOOL capture = argc == 3 && on12 && !strcmp(argv[2], "--capture");
    const BOOL bgra = argc == 3 && on12 && !strcmp(argv[2], "--bgra");
    IDirect3D9 *d3d;
    if (on12) {
        typedef IDirect3D9 *(WINAPI *create_on12_fn)(UINT, d3d9on12_args *, UINT);
        const HMODULE module = GetModuleHandleW(L"d3d9.dll");
        const create_on12_fn create = module ?
            (create_on12_fn)(void *)GetProcAddress(module, "Direct3DCreate9On12") : NULL;
        d3d9on12_args options = {.enable = TRUE};
        d3d = create ? create(D3D_SDK_VERSION, &options, 1) : NULL;
    } else {
        d3d = Direct3DCreate9(D3D_SDK_VERSION);
    }
    if (!d3d) {
        printf("[FAIL] Direct3DCreate9\n");
        return 1;
    }
    printf("[INFO] selected API: %s\n", on12 ? "Direct3DCreate9On12" : "Direct3DCreate9");
    D3DADAPTER_IDENTIFIER9 id;
    IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id);
    printf("[INFO] adapter: %s (driver %s)\n", id.Description, id.Driver);

    WNDCLASSA wc = { 0, wndproc, 0, 0, GetModuleHandleA(NULL), NULL, LoadCursor(NULL, IDC_ARROW), NULL, NULL,
                     "d3d9test" };
    RegisterClassA(&wc);
    const char *title = capture ? "D3D9On12 OBS capture target" : "d3d9test";
    HWND hwnd = CreateWindowA("d3d9test", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 480, NULL,
                              NULL, wc.hInstance, NULL);

    if (bgra)
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    D3DPRESENT_PARAMETERS pp = { 0 };
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = bgra ? D3DFMT_A8R8G8B8 : D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = 64;
    pp.BackBufferHeight = 64;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    IDirect3DDevice9 *dev = NULL;
    HRESULT hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                         D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) {
        printf("[FAIL] CreateDevice HAL = 0x%08lx\n", hr);
        return 1;
    }
    printf("[PASS] CreateDevice HAL\n");

    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(64, 128, 191), 1.0f, 0);
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    IDirect3DDevice9_CreateOffscreenPlainSurface(dev, 64, 64, pp.BackBufferFormat, D3DPOOL_SYSTEMMEM, &sys, NULL);
    hr = IDirect3DDevice9_GetRenderTargetData(dev, bb, sys);
    D3DLOCKED_RECT lr;
    int ok = 0;
    if (SUCCEEDED(hr) && SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
        const unsigned char *px = (const unsigned char *)lr.pBits + 32 * lr.Pitch + 32 * 4; /* BGRX */
        ok = abs(px[2] - 64) <= 1 && abs(px[1] - 128) <= 1 && abs(px[0] - 191) <= 1;
        printf("[%s] readback pixel R=%u G=%u B=%u (expect 64 128 191)\n", ok ? "PASS" : "FAIL", px[2], px[1], px[0]);
        IDirect3DSurface9_UnlockRect(sys);
    } else {
        printf("[FAIL] GetRenderTargetData/LockRect 0x%08lx\n", hr);
    }

    const ULONGLONG start = GetTickCount64();
    const ULONGLONG duration = capture ? 60000 : 3000;
    unsigned frames = 0;
    BOOL closed = FALSE;
    BOOL saw_red = FALSE, saw_blue = FALSE;
    ULONGLONG next_sample = start;
    while (!closed && GetTickCount64() - start < duration) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                closed = TRUE;
                break;
            }
            DispatchMessageA(&msg);
        }
        if (closed)
            break;
        const BOOL alternate = (capture || bgra) && ((GetTickCount64() - start) / 750) % 2;
        const D3DCOLOR color = (capture || bgra) ? (alternate ? D3DCOLOR_XRGB(220, 48, 30) : D3DCOLOR_XRGB(28, 95, 211))
                                       : D3DCOLOR_XRGB(frames % 256, 80, 160);
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, color, 1.0f, 0);
        if (FAILED(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) {
            printf("[FAIL] Present\n");
            return 1;
        }
        frames++;
        if (bgra && GetTickCount64() >= next_sample) {
            RECT client;
            GetClientRect(hwnd, &client);
            POINT center = {client.right / 2, client.bottom / 2};
            ClientToScreen(hwnd, &center);
            HDC screen = GetDC(NULL);
            if (screen) {
                const COLORREF pixel = GetPixel(screen, center.x, center.y);
                ReleaseDC(NULL, screen);
                if (!saw_red && pixel == RGB(220, 48, 30)) {
                    saw_red = TRUE;
                    printf("[INFO] BGRA present displayed red\n");
                }
                if (!saw_blue && pixel == RGB(28, 95, 211)) {
                    saw_blue = TRUE;
                    printf("[INFO] BGRA present displayed blue\n");
                }
            }
            next_sample = GetTickCount64() + 100;
        }
    }
    const double elapsed = (GetTickCount64() - start) / 1000.0;
    printf("[PASS] presented %u frames (%.1f fps)\n", frames, elapsed > 0 ? frames / elapsed : 0.0);
    if (bgra) {
        printf("[%s] BGRA desktop pixels red=%d blue=%d\n", saw_red && saw_blue ? "PASS" : "FAIL",
               saw_red, saw_blue);
        ok = ok && saw_red && saw_blue;
    }
    return ok ? 0 : 1;
}
