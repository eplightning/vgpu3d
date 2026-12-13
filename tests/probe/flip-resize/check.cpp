// SPDX-License-Identifier: MIT
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

using Microsoft::WRL::ComPtr;

static void check(HRESULT hr, const char *op)
{
    if (hr != S_OK) {
        printf("FAIL %s hr=0x%08lx\n", op, (unsigned long)hr);
        std::exit(1);
    }
}

struct Test {
    HWND window{};
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGISwapChain1> chain;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool sizing = false, drawing = false, pending = false;
    UINT w = 0, h = 0, frames = 0, drags = 0, resizes = 0;
    UINT mixed = 0, stale = 0, bad = 0, delayed = 0;
    int last = -1;

    void init()
    {
        check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,
            D3D11_SDK_VERSION,&dev,nullptr,&ctx), "CreateDevice");
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        check(dev.As(&dx), "DXGI");
        check(dx->GetAdapter(&adapter), "Adapter");
        check(adapter->GetParent(IID_PPV_ARGS(&factory)), "Factory");
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 3;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        check(factory->CreateSwapChainForHwnd(dev.Get(),window,&d,nullptr,nullptr,&chain), "CreateFlip");
        check(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER), "Association");
    }

    // Capture all samples in one desktop blit so a composition between reads
    // cannot be mistaken for a torn frame.
    int capture(int attempt)
    {
        POINT pt{};
        ClientToScreen(window,&pt);
        int width = int(w)*3/4, height = int(h)*3/4;
        HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
        HBITMAP bitmap = CreateCompatibleBitmap(screen,width,height);
        HGDIOBJ old = SelectObject(dc,bitmap);
        if (!bitmap || !old || !BitBlt(dc,0,0,width,height,screen,pt.x+w/8,pt.y+h/8,SRCCOPY))
            check(E_FAIL,"Capture");
        int first = -1;
        bool split = false;
        for (int y = 0; y < 9; ++y) {
            for (int x = 0; x < 5; ++x) {
                COLORREF pixel = GetPixel(dc, x*(width-1)/4, y*(height-1)/8);
                if (pixel == CLR_INVALID) check(E_FAIL,"GetPixel");
                int id = 0;
                for (int j = 0; j < 3; ++j) {
                    int channel = (pixel >> (8*j)) & 255;
                    int level = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? (channel >= 128) : channel/32;
                    id |= level << (j*3);
                }
                if (first < 0) first = id;
                if (id != first && !split && attempt == 0)
                    printf("split frame=%u origin=%ld,%ld topLeft=%d point=%d,%d id=%d rgb=%06lx\n",
                           frames,pt.x,pt.y,first,int(w/8)+x*(width-1)/4,int(h/8)+y*(height-1)/8,
                           id,(unsigned long)pixel);
                split |= id != first;
            }
        }
        SelectObject(dc,old);
        DeleteObject(bitmap);
        DeleteDC(dc);
        ReleaseDC(nullptr,screen);
        return split ? -2 : first;
    }

    void frame(bool resizeOnly)
    {
        if (!chain || drawing || IsIconic(window)) return;
        RECT r{};
        GetClientRect(window,&r);
        if (r.right < 64 || r.bottom < 64) return;
        bool resized = w != UINT(r.right) || h != UINT(r.bottom);
        if (resizeOnly && !resized) return;
        drawing = true;
        w = r.right;
        h = r.bottom;
        if (resized && frames) {
            check(chain->ResizeBuffers(0,w,h,DXGI_FORMAT_UNKNOWN,0),"ResizeBuffers");
            ++resizes;
            if (sizing) ++drags;
        }
        ++frames;
        bool fp16 = format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        const int primary[] = {1,8,64,9,72,65};
        int id = fp16 ? primary[(frames-1)%6] : int((frames*9+203)%512);
        float color[] = {0,0,0,1};
        for (int i=0; i<3; ++i) {
            int level = (id >> (i*3)) & 7;
            color[i] = fp16 ? float(level) : float(level*32+16)/255;
        }
        {
            ComPtr<ID3D11Texture2D> buffer;
            ComPtr<ID3D11RenderTargetView> view;
            check(chain->GetBuffer(0,IID_PPV_ARGS(&buffer)),"GetBuffer");
            check(dev->CreateRenderTargetView(buffer.Get(),nullptr,&view),"RTV");
            ctx->ClearRenderTargetView(view.Get(),color);
        }
        check(chain->Present(1,0),"Present");
        int observed = -1, tries = 0;
        bool seen = false, confirmed = false;
        do {
            check(DwmFlush(),"DwmFlush");
            observed = capture(tries);
            ++tries;
            if (observed == id) {
                if (seen) { confirmed = true; break; }
                seen = true;
            } else if (observed == -2) {
                ++mixed;
            } else if (seen) {
                break;
            } else if (last != -1 && observed != last) {
                ++bad;
            } else {
                ++delayed;
            }
        } while (tries < 10);
        if (!confirmed) ++stale;
        printf("frame=%u size=%ux%u resize=%d drag=%d expected=%d observed=%d captures=%d mixed=%u stale=%u unexpected=%u\n",
               frames,w,h,resized,sizing,id,observed,tries,mixed,stale,bad);
        last = id;
        drawing = false;
    }
};

static Test test;
static LRESULT CALLBACK wnd(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ENTERSIZEMOVE: test.sizing = true; return 0;
    case WM_EXITSIZEMOVE: test.sizing = false; return 0;
    case WM_SIZE:
        // During live sizing, DWM can still clip the window to its old extent
        // until the window-position transaction returns to the message loop.
        if (!test.pending && test.chain) {
            test.pending = true;
            if (!PostMessageW(hwnd,WM_APP,0,0)) check(E_FAIL,"Post resize");
        }
        return 0;
    case WM_APP:
        test.pending = false;
        test.frame(true);
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CLOSE: std::exit(2);
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}

int main(int argc,char **argv)
{
    setvbuf(stdout,nullptr,_IONBF,0);
    SetProcessDPIAware();
    bool hdr = argc > 1 && !strcmp(argv[1],"--fp16");
    if (hdr) test.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr,IDC_ARROW);
    wc.lpszClassName = L"VgpuResizeProbe";
    if (!RegisterClassW(&wc)) check(E_FAIL,"RegisterClass");
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST,wc.lpszClassName,
        hdr ? L"FP16 flip pixel check - leave visible" : L"Drag bottom-right corner in and out for 12 seconds, then release",
        WS_OVERLAPPEDWINDOW,80,90,812,506,nullptr,nullptr,wc.hInstance,nullptr);
    if (!hwnd) check(E_FAIL,"Window");
    test.window = hwnd;
    printf("pid=%lu format=%d\n", GetCurrentProcessId(),test.format);
    ShowWindow(hwnd,SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    test.init();
    test.frame(false);
    ULONGLONG start = GetTickCount64();
    MSG m{};
    while (GetTickCount64()-start < (hdr ? 1500u : 12000u)) {
        while (PeekMessage(&m,nullptr,0,0,PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
        if (!test.sizing && hdr) test.frame(false);
        Sleep(hdr ? 90 : 10);
    }
    SetWindowTextW(hwnd,L"Automatic resize check - leave visible");
    const SIZE jump[] = {{851,511},{907,587},{1179,866},{1477,1094},{1610,1184}};
    for (auto size : jump) {
        if (size.cx + 120 > GetSystemMetrics(SM_CXSCREEN) ||
            size.cy + 180 > GetSystemMetrics(SM_CYSCREEN)) continue;
        RECT bounds{}, client{};
        GetWindowRect(hwnd,&bounds);
        GetClientRect(hwnd,&client);
        if (!SetWindowPos(hwnd,nullptr,80,90,size.cx+bounds.right-bounds.left-client.right,
                          size.cy+bounds.bottom-bounds.top-client.bottom,SWP_NOZORDER))
            check(E_FAIL,"Resize jump");
        while (PeekMessage(&m,nullptr,0,0,PM_REMOVE)) DispatchMessage(&m);
        test.frame(true);
        printf("jump requested=%ldx%ld actual=%ux%u\n", size.cx,size.cy,test.w,test.h);
    }
    for (int i=0; i<32; ++i) {
        int step = i < 16 ? i : 31-i;
        if (!SetWindowPos(hwnd,nullptr,80,90,645+step*19,389+step*11,SWP_NOZORDER))
            check(E_FAIL,"SetWindowPos");
        while (PeekMessage(&m,nullptr,0,0,PM_REMOVE)) DispatchMessage(&m);
        test.frame(true);
        Sleep(20);
    }
    bool ok = !test.stale && !test.mixed && !test.bad && test.resizes>=30;
    printf("%s frames=%u resizes=%u dragResizes=%u mixed=%u stale=%u unexpected=%u pendingCaptures=%u\n",
           ok ? "PASS" : "FAIL",test.frames,test.resizes,test.drags,test.mixed,test.stale,test.bad,test.delayed);
    if (!hdr && !test.drags) {
        puts("INCOMPLETE no manual resize observed");
        return 2;
    }
    return ok ? 0 : 1;
}
