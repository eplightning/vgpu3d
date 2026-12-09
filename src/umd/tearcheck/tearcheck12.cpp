/*
 * tearcheck12 - tearcheck through D3D12 (vkd3d-proton, which presents through the Vulkan Win32 WSI):
 * a flip-model D3D12 swap chain shows full-window solid red and blue on alternate frames, each drawn
 * with a deliberately heavy pixel shader, while a capture thread BitBlts the window's client area from
 * the screen every ~10 ms and counts captures that contain both colours (two frames mixed).  The first
 * mixed captures are saved as tearcheck12-N.bmp.
 * Usage: tearcheck12 [seconds [shader_loops [sync_interval [buffers [fs]]]]]   (default 20 400 0 3 0)
 * fs: 0 window, 1 borderless fullscreen window, 2 exclusive fullscreen (screen captures then show only
 * DWM's desktop; the driver's TearCheck counters see the frames).
 * An optional Hz argument after fs enables fixed-frame pacing.
 * The next argument selects the color depth, 8 by default or 10 for RGB10A2.
 * Build: build/build_tests.sh.
 * SPDX-License-Identifier: MIT
 */
#include <windows.h>
#include "paced_frames.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *shader_src =
    "cbuffer C : register(b0) { float4 col; uint loops; };\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target {\n"
    "  float a = pos.x * 0.001 + pos.y * 0.002;\n"
    "  [loop] for (uint i = 0; i < loops; i++) a = frac(sin(a * 12.9898 + i) * 43758.5453);\n"
    "  return col + a * 1e-6; }\n";

typedef HRESULT(WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR,
                                         LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static HWND g_hwnd;
static volatile LONG g_stop;
static LONG g_captures, g_mixed, g_red, g_blue, g_other;
static LONG g_visible_red, g_visible_blue;
static const UINT MAX_BUFFERS = 4;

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
capture_thread(void *)
{
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    POINT o = { 0, 0 };
    ClientToScreen(g_hwnd, &o);
    const int w = rc.right, h = rc.bottom;
    HDC screen = GetDC(NULL), mem = CreateCompatibleDC(screen);
    BITMAPINFO bi = {};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB };
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(mem, bmp);
    Sleep(1500);
    int saved = 0;
    while (!g_stop) {
        if (!BitBlt(mem, 0, 0, w, h, screen, o.x, o.y, SRCCOPY)) {
            Sleep(10);
            continue;
        }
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
        g_visible_red += red > n / 2;
        g_visible_blue += blue > n / 2;
        g_other += other > n / 2;
        if (red > n / 33 && blue > n / 33) {
            g_mixed++;
            if (saved < 5) {
                char name[32];
                snprintf(name, sizeof(name), "tearcheck12-%d.bmp", ++saved);
                save_bmp(name, &bi, bits, w * h * 4);
            }
        } else if (red >= blue) {
            g_red++;
        } else {
            g_blue++;
        }
        Sleep(10);
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return 0;
}

struct CallTiming {
    UINT count = 0;
    LONGLONG ticks = 0;
    LONGLONG peak = 0;

    void add(LONGLONG start, LONGLONG end)
    {
        const LONGLONG elapsed = end - start;
        ++count;
        ticks += elapsed;
        if (elapsed > peak)
            peak = elapsed;
    }

    void print(const char *name, double microseconds_per_tick) const
    {
        printf("%s: count=%u total_ms=%.1f mean_us=%.1f max_us=%.1f\n",
               name, count, ticks * microseconds_per_tick / 1000.0,
               count ? ticks * microseconds_per_tick / count : 0.0,
               peak * microseconds_per_tick);
    }
};

static LONGLONG
performance_ticks()
{
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return ticks.QuadPart;
}

static bool
report_device_loss(ID3D12Device *device, const char *operation, HRESULT result)
{
    const HRESULT reason = device->GetDeviceRemovedReason();
    if (SUCCEEDED(reason) && result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET)
        return false;

    printf("D3D12 device lost at %s: result=0x%08lx reason=0x%08lx\n", operation,
           static_cast<unsigned long>(result), static_cast<unsigned long>(reason));
    return true;
}

int
main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    UINT loops = argc > 2 ? (UINT)atoi(argv[2]) : 400;
    UINT interval = argc > 3 ? (UINT)atoi(argv[3]) : 0;
    UINT buffers = argc > 4 ? (UINT)atoi(argv[4]) : 3;
    if (buffers < 2 || buffers > MAX_BUFFERS)
        buffers = 3;
    int fs = argc > 5 ? atoi(argv[5]) : 0;
    const int target_hz = argc > 6 ? atoi(argv[6]) : 0;
    const int color_depth = argc > 7 ? atoi(argv[7]) : 8;
    if (color_depth != 8 && color_depth != 10)
        return 1;
    const DXGI_FORMAT format = color_depth == 10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    SetProcessDPIAware();

    WNDCLASSA wc = {};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "tearcheck12";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    if (fs)
        g_hwnd = CreateWindowA("tearcheck12", "tearcheck12 (flip-model D3D12)", WS_POPUP | WS_VISIBLE, 0, 0,
                               GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), NULL, NULL, wc.hInstance,
                               NULL);
    else {
        const RECT rect = tearcheck_window_rect();
        g_hwnd = CreateWindowA("tearcheck12", "tearcheck12 (flip-model D3D12)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                               NULL, NULL, wc.hInstance, NULL);
    }
    SetForegroundWindow(g_hwnd);

    ID3D12Device *dev;
    if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        printf("[FAIL] D3D12CreateDevice\n");
        return 1;
    }
    if (target_hz && !paced_show_module(
#ifdef _WIN64
            GetModuleHandleW(L"vkd3d_d3d12core.dll"),
#else
            GetModuleHandleW(L"vkd3d32_d3d12core.dll"),
#endif
            "vkd3d D3D12"))
        return 1;
    if (target_hz && !paced_show_venus())
        return 1;

    D3D12_COMMAND_QUEUE_DESC qd = {};
    ID3D12CommandQueue *queue;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    IDXGIFactory4 *fac;
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Format = format;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = buffers;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1 *sc1;
    if (FAILED(fac->CreateSwapChainForHwnd(queue, g_hwnd, &sd, NULL, NULL, &sc1))) {
        printf("[FAIL] CreateSwapChainForHwnd\n");
        return 1;
    }
    IDXGISwapChain3 *sc;
    sc1->QueryInterface(IID_PPV_ARGS(&sc));
    if (fs == 2) {
        HRESULT hr = E_FAIL;
        for (int tries = 0; tries < 50; tries++) {
            SetForegroundWindow(g_hwnd);
            hr = sc->SetFullscreenState(TRUE, NULL);
            if (hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
                break;
            Sleep(200);
        }
        printf("SetFullscreenState hr=0x%08lx\n", hr);
        sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, buffers };
    ID3D12DescriptorHeap *heap;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12Resource *bb[MAX_BUFFERS];
    ID3D12CommandAllocator *alloc[MAX_BUFFERS];
    UINT64 used[MAX_BUFFERS] = {};
    for (UINT i = 0; i < buffers; i++) {
        sc->GetBuffer(i, IID_PPV_ARGS(&bb[i]));
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * inc;
        dev->CreateRenderTargetView(bb[i], NULL, h);
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i]));
    }
    D3D12_RESOURCE_DESC rd = bb[0]->GetDesc();

    D3D12_ROOT_PARAMETER rp = {};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp.Constants.Num32BitValues = 5;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = { 1, &rp };
    ID3DBlob *rsb, *err = NULL;
    D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err);
    ID3D12RootSignature *rs;
    dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs));

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    ID3DBlob *vsb = NULL, *psb = NULL;
    if (!compile ||
        FAILED(compile(shader_src, strlen(shader_src), "tearcheck12", NULL, NULL, "vs", "vs_5_0", 0, 0, &vsb, NULL)) ||
        FAILED(compile(shader_src, strlen(shader_src), "tearcheck12", NULL, NULL, "ps", "ps_5_0", 0, 0, &psb, NULL))) {
        printf("[FAIL] shader compile\n");
        return 1;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.VS = { vsb->GetBufferPointer(), vsb->GetBufferSize() };
    pd.PS = { psb->GetBufferPointer(), psb->GetBufferSize() };
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = ~0u;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = format;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState *pso;
    if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        printf("[FAIL] CreateGraphicsPipelineState\n");
        return 1;
    }
    ID3D12GraphicsCommandList *cl;
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], pso, IID_PPV_ARGS(&cl));
    cl->Close();
    ID3D12Fence *fence;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        printf("[FAIL] CreateFence\n");
        return 1;
    }
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!ev) {
        printf("[FAIL] CreateEvent\n");
        return 1;
    }
    UINT64 fv = 0;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    CallTiming submit, present, signal, backbuffer_wait;
    bool fence_ok = true;
    bool device_lost = false;

    paced_frames paced = {};
    if (!paced_frames_init(&paced, seconds, target_hz))
        return 1;
    HANDLE cap = paced.hz ? NULL : CreateThread(NULL, 0, capture_thread, NULL, 0, NULL);
    const ULONGLONG start = GetTickCount64(), end = start + (ULONGLONG)seconds * 1000;
    UINT frame = 0;
    MSG msg;
    while (paced.hz ? frame < paced.target + paced.warmup : GetTickCount64() < end) {
        const LONGLONG frame_start = paced.hz ? paced_ticks() : 0;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        UINT i = sc->GetCurrentBackBufferIndex();
        const UINT64 ready_value = fence->GetCompletedValue();
        if (ready_value == UINT64_MAX) {
            device_lost = report_device_loss(dev, "GetCompletedValue", DXGI_ERROR_DEVICE_REMOVED);
            break;
        }
        if (ready_value < used[i]) {
            const LONGLONG wait_start = performance_ticks();
            const HRESULT registered = fence->SetEventOnCompletion(used[i], ev);
            const bool ready = SUCCEEDED(registered) && WaitForSingleObject(ev, 3000) == WAIT_OBJECT_0;
            backbuffer_wait.add(wait_start, performance_ticks());
            if (!ready) {
                device_lost = report_device_loss(dev, "back-buffer fence", registered);
                if (!device_lost)
                    printf("[FAIL] backbuffer fence did not complete\n");
                fence_ok = false;
                break;
            }
        }
        HRESULT reset = alloc[i]->Reset();
        if (SUCCEEDED(reset))
            reset = cl->Reset(alloc[i], pso);
        if (FAILED(reset)) {
            device_lost = report_device_loss(dev, "command list reset", reset);
            if (!device_lost)
                printf("[FAIL] command list reset\n");
            fence_ok = false;
            break;
        }
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = bb[i];
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->ResourceBarrier(1, &b);
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * inc;
        cl->OMSetRenderTargets(1, &h, FALSE, NULL);
        D3D12_VIEWPORT vp = { 0, 0, (float)rd.Width, (float)rd.Height, 0, 1 };
        D3D12_RECT sr = { 0, 0, (LONG)rd.Width, (LONG)rd.Height };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sr);
        cl->SetGraphicsRootSignature(rs);
        float col[4] = { (frame & 1) ? 0.f : 1.f, 0.f, (frame & 1) ? 1.f : 0.f, 1.f };
        cl->SetGraphicsRoot32BitConstants(0, 4, col, 0);
        cl->SetGraphicsRoot32BitConstants(0, 1, &loops, 4);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->DrawInstanced(3, 1, 0, 0);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cl->ResourceBarrier(1, &b);
        const HRESULT closed = cl->Close();
        if (FAILED(closed)) {
            device_lost = report_device_loss(dev, "command list close", closed);
            if (!device_lost)
                printf("[FAIL] command list close\n");
            fence_ok = false;
            break;
        }
        ID3D12CommandList *lists[] = { cl };
        const LONGLONG submit_start = performance_ticks();
        queue->ExecuteCommandLists(1, lists);
        const LONGLONG present_start = performance_ticks();
        submit.add(submit_start, present_start);
        const HRESULT phr = sc->Present(interval, 0);
        present.add(present_start, performance_ticks());
        if (FAILED(phr) || (paced.hz && phr != S_OK)) {
            device_lost = report_device_loss(dev, "Present", phr);
            if (!device_lost)
                printf("[FAIL] Present\n");
            fence_ok = false;
            break;
        }
        const LONGLONG signal_start = performance_ticks();
        const HRESULT signaled = queue->Signal(fence, ++fv);
        signal.add(signal_start, performance_ticks());
        if (FAILED(signaled)) {
            device_lost = report_device_loss(dev, "queue signal", signaled);
            if (!device_lost)
                printf("[FAIL] command queue signal\n");
            fence_ok = false;
            break;
        }
        used[i] = fv;
        if (!paced_frames_step(&paced, ++frame, frame_start)) {
            puts("[FAIL] frame pacing timer");
            fence_ok = false;
            break;
        }
    }
    const bool paced_ok = paced_frames_finish(&paced);
    if (!device_lost) {
        HRESULT hr = fence_ok ? queue->Signal(fence, ++fv) : E_FAIL;
        if (SUCCEEDED(hr))
            hr = fence->SetEventOnCompletion(fv, ev);
        const UINT64 completed = SUCCEEDED(hr) && WaitForSingleObject(ev, 3000) == WAIT_OBJECT_0
            ? fence->GetCompletedValue() : 0;
        fence_ok = completed >= fv && completed != UINT64_MAX;
        if (!fence_ok)
            device_lost = report_device_loss(dev, "final fence", completed == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : hr);
        if (!device_lost)
            printf("[%s] final D3D12 fence: completed=%llu requested=%llu\n",
                   fence_ok ? "PASS" : "FAIL", completed, fv);
    }
    const double microseconds_per_tick = 1e6 / frequency.QuadPart;
    submit.print("ExecuteCommandLists", microseconds_per_tick);
    present.print("Present", microseconds_per_tick);
    signal.print("QueueSignal", microseconds_per_tick);
    backbuffer_wait.print("BackBufferWait", microseconds_per_tick);
    CloseHandle(ev);
    if (fs == 2)
        sc->SetFullscreenState(FALSE, NULL);
    InterlockedExchange(&g_stop, 1);
    if (cap)
        WaitForSingleObject(cap, INFINITE);
    double secs = (GetTickCount64() - start) / 1000.0;
    printf("frames %u (%.1f fps, %u shader loops, interval %u, %u buffers, fs %d)\n", frame, frame / secs, loops,
           interval, buffers, fs);
    if (cap) {
        printf("captures %ld: red %ld, blue %ld, mixed %ld, mostly-other %ld\n", g_captures, g_red, g_blue, g_mixed,
               g_other);
        printf("Visible colors: red=%ld blue=%ld format=%u\n", g_visible_red, g_visible_blue, (UINT)format);
        printf("[%s] mixed-frame captures: %ld of %ld\n", g_mixed ? "FAIL" : "PASS", g_mixed, g_captures);
        CloseHandle(cap);
    }
    cl->Release();
    for (UINT i = 0; i < buffers; i++) {
        bb[i]->Release();
        alloc[i]->Release();
    }
    sc->Release();
    sc1->Release();
    queue->Release();
    fence->Release();
    heap->Release();
    pso->Release();
    rs->Release();
    rsb->Release();
    if (err)
        err->Release();
    psb->Release();
    vsb->Release();
    fac->Release();
    dev->Release();
    FreeLibrary(dc);
    return device_lost ? 3 : !fence_ok || !paced_ok ? 1 : g_mixed ? 2 : 0;
}
