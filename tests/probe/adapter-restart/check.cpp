// SPDX-License-Identifier: MIT
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using Microsoft::WRL::ComPtr;

static void check(HRESULT hr, const char *op)
{
    if (hr != S_OK) {
        printf("FAIL %s hr=0x%08lx\n", op, (unsigned long)hr);
        std::exit(1);
    }
}

static void marker(const char *name)
{
    FILE *f = fopen(name, "w");
    if (!f) check(E_FAIL, "marker");
    fclose(f);
}

static void pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    Sleep(15);
}

static void waitFor(const char *name)
{
    ULONGLONG end = GetTickCount64() + 120000;
    while (GetFileAttributesA(name) == INVALID_FILE_ATTRIBUTES) {
        if (GetTickCount64() > end) check(E_FAIL, name);
        pump();
    }
}

struct Device {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;

    void init()
    {
        check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
              nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx),"D3D11CreateDevice");
    }
};

struct Round {
    Device producer, consumer;
    ComPtr<ID3D11Texture2D> shared, opened;
    ComPtr<IDXGISwapChain1> chain;

    void init(HWND window)
    {
        producer.init();
        consumer.init();
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        DXGI_ADAPTER_DESC ad{};
        check(consumer.dev.As(&dx),"IDXGIDevice");
        check(dx->GetAdapter(&adapter),"GetAdapter");
        check(adapter->GetDesc(&ad),"GetDesc");
        printf("adapter=%08lx:%08lx\n", ad.AdapterLuid.HighPart, ad.AdapterLuid.LowPart);
        check(adapter->GetParent(IID_PPV_ARGS(&factory)),"GetParent");
        DXGI_SWAP_CHAIN_DESC1 sc{};
        sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.BufferCount = 3;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        check(factory->CreateSwapChainForHwnd(consumer.dev.Get(),window,&sc,nullptr,nullptr,&chain),"CreateFlip");
        ComPtr<ID3D11Texture2D> buffer;
        check(chain->GetBuffer(0,IID_PPV_ARGS(&buffer)),"GetBuffer");
        D3D11_TEXTURE2D_DESC desc{};
        buffer->GetDesc(&desc);
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        check(producer.dev->CreateTexture2D(&desc,nullptr,&shared),"Create shared");
        ComPtr<IDXGIResource> resource;
        check(shared.As(&resource),"IDXGIResource");
        HANDLE handle;
        check(resource->GetSharedHandle(&handle),"Export");
        check(consumer.dev->OpenSharedResource(handle,IID_PPV_ARGS(&opened)),"Open");
    }

    void frame(HWND window, int color)
    {
        ComPtr<ID3D11RenderTargetView> view;
        check(producer.dev->CreateRenderTargetView(shared.Get(),nullptr,&view),"RTV");
        float rgba[] = {0,0,0,1};
        rgba[color] = 1;
        producer.ctx->ClearRenderTargetView(view.Get(),rgba);
        ComPtr<ID3D11Query> completion;
        const D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        check(producer.dev->CreateQuery(&query,&completion),"Query");
        producer.ctx->End(completion.Get());
        producer.ctx->Flush();
        ULONGLONG limit = GetTickCount64() + 5000;
        HRESULT hr;
        while ((hr = producer.ctx->GetData(completion.Get(),nullptr,0,0)) == S_FALSE &&
               GetTickCount64() < limit) pump();
        check(hr,"Complete producer");
        ComPtr<ID3D11Texture2D> buffer;
        check(chain->GetBuffer(0,IID_PPV_ARGS(&buffer)),"Buffer");
        consumer.ctx->CopyResource(buffer.Get(),opened.Get());
        check(chain->Present(1,0),"Present");
        RECT rc;
        GetClientRect(window,&rc);
        POINT origin{};
        ClientToScreen(window,&origin);
        int matches = 0;
        COLORREF pixel = 0;
        for (int i=0; i<30 && matches<2; ++i) {
            pump();
            check(DwmFlush(),"DwmFlush");
            HDC screen = GetDC(nullptr);
            bool good = true;
            for (int x=1; x<=3 && good; x++) for (int y=1; y<=3 && good; y++) {
                pixel = GetPixel(screen,origin.x+x*rc.right/4,origin.y+y*rc.bottom/4);
                for (int j=0; j<3; j++) {
                    int value = (pixel >> (8*j)) & 255;
                    good &= j==color ? value>210 : value<45;
                }
            }
            ReleaseDC(nullptr,screen);
            matches = good ? matches+1 : 0;
        }
        printf("channel=%d captured=%06lx matches=%d\n",color,pixel,matches);
        if (matches<2) check(E_FAIL,"desktop pixels");
    }
};

struct QueueTest {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;

    void run()
    {
        check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)),"D3D12CreateDevice");
        const LUID id = device->GetAdapterLuid();
        printf("D3D12 adapter=%08lx:%08lx\n",id.HighPart,id.LowPart);
        D3D12_COMMAND_QUEUE_DESC desc{};
        check(device->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)),"CreateCommandQueue");
        check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"CreateFence");
        HANDLE event = CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!event) check(E_FAIL,"CreateEvent");
        check(fence->SetEventOnCompletion(1,event),"SetEventOnCompletion");
        check(queue->Signal(fence.Get(),1),"Signal");
        DWORD result = WaitForSingleObject(event,5000);
        CloseHandle(event);
        if (result != WAIT_OBJECT_0 || fence->GetCompletedValue()!=1) check(E_FAIL,"D3D12 fence");
        check(device->GetDeviceRemovedReason(),"D3D12 device status");
    }
};

int main(int argc, char **argv)
{
    setvbuf(stdout,nullptr,_IONBF,0);
    SetProcessDPIAware();
    printf("pid=%lu bits=%u\n",GetCurrentProcessId(),unsigned(sizeof(void*)*8));
    if (argc == 2 && !strcmp(argv[1],"--queue")) {
        QueueTest old;
        old.run();
        marker("ready");
        waitFor("resume");
        printf("old device status=0x%08lx\n",(unsigned long)old.device->GetDeviceRemovedReason());
        QueueTest fresh;
        fresh.run();
        puts("PASS recreated D3D12 device and queue fence");
        return 0;
    }
    HWND window = CreateWindowExW(WS_EX_TOPMOST,L"STATIC",L"Shared flip recovery",
        WS_POPUP|WS_VISIBLE,sizeof(void*)==8 ? 40 : 400,60,320,216,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!window) check(E_FAIL,"window");
    Round old;
    old.init(window);
    if (argc == 2 && !strcmp(argv[1],"--motion")) {
        ComPtr<ID3D11Texture2D> buffer;
        ComPtr<ID3D11RenderTargetView> view;
        check(old.chain->GetBuffer(0,IID_PPV_ARGS(&buffer)),"Buffer");
        check(old.consumer.dev->CreateRenderTargetView(buffer.Get(),nullptr,&view),"Motion RTV");
        LARGE_INTEGER time;
        QueryPerformanceCounter(&time);
        printf("start=%lld\n",time.QuadPart);
        ULONGLONG end = GetTickCount64() + 18000;
        unsigned count = 0;
        while (GetTickCount64() < end) {
            MSG msg;
            while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            float rgba[] = {0.15f,0.25f,0.4f+0.15f*float(count%120)/120.f,1};
            old.consumer.ctx->ClearRenderTargetView(view.Get(),rgba);
            check(old.chain->Present(1,0),"Motion Present");
            count++;
        }
        QueryPerformanceCounter(&time);
        printf("end=%lld frames=%u\n",time.QuadPart,count);
        return 0;
    }
    old.frame(window,0);
    old.frame(window,1);
    marker("ready");
    waitFor("resume");
    printf("old device status=0x%08lx\n",(unsigned long)old.producer.dev->GetDeviceRemovedReason());
    old.chain.Reset();
    old.consumer.ctx->Flush();
    // Retain the original devices and shared textures until the replacement has displayed.
    Round fresh;
    fresh.init(window);
    fresh.frame(window,2);
    fresh.frame(window,0);
    fresh.frame(window,1);
    puts("PASS recreated sharing and DWM pixels");
    return 0;
}
