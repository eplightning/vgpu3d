/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>

using Microsoft::WRL::ComPtr;
constexpr UINT side = 32;
constexpr UINT iterations = 24;
constexpr DWORD timeout_ms = 5000;
constexpr D3DFORMAT format = D3DFMT_A8B8G8R8;
constexpr GUID on12_iid = {0xe7fda234, 0xb589, 0x4049, {0x94, 0x0d, 0x88, 0x78, 0x97, 0x75, 0x31, 0xc8}};

struct Device9On12 : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetD3D12Device(REFIID iid, void **device) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnwrapUnderlyingResource(IDirect3DResource9 *resource,
        ID3D12CommandQueue *queue, REFIID iid, void **unwrapped) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReturnUnderlyingResource(IDirect3DResource9 *resource,
        UINT count, UINT64 *values, ID3D12Fence **fences) = 0;
};

struct On12Args {
    BOOL enable;
    IUnknown *device;
    IUnknown *queues[2];
    UINT count;
    UINT node;
};

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};

struct Device9 {
    HWND window = nullptr;
    ComPtr<IDirect3DDevice9Ex> device;
    ComPtr<Device9On12> interop;
    ~Device9() {
        interop.Reset();
        device.Reset();
        if (window) DestroyWindow(window);
    }
};

static bool check(const char *operation, HRESULT result)
{
    if (FAILED(result))
        printf("FAIL %s (0x%08lx)\n", operation, static_cast<unsigned long>(result));
    return SUCCEEDED(result);
}

static bool init(Device9 &ctx)
{
    auto module = LoadLibraryExW(L"d3d9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return check("load system d3d9", HRESULT_FROM_WIN32(GetLastError()));

    using Create9On12Ex = HRESULT (WINAPI *)(UINT, On12Args *, UINT, IDirect3D9Ex **);
    auto create = reinterpret_cast<Create9On12Ex>(
        reinterpret_cast<void *>(GetProcAddress(module, "Direct3DCreate9On12Ex")));
    ComPtr<IDirect3D9Ex> api;
    On12Args args = {};
    args.enable = TRUE;
    if (!create || !check("Direct3DCreate9On12Ex", create(D3D_SDK_VERSION, &args, 1, &api)))
        return false;

    ctx.window = CreateWindowW(L"STATIC", L"D3D9On12 shared texture test", WS_OVERLAPPEDWINDOW,
                              0, 0, 128, 128, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!ctx.window)
        return check("create window", HRESULT_FROM_WIN32(GetLastError()));

    D3DPRESENT_PARAMETERS present = {};
    present.Windowed = TRUE;
    present.SwapEffect = D3DSWAPEFFECT_DISCARD;
    present.BackBufferFormat = D3DFMT_X8R8G8B8;
    present.BackBufferWidth = side;
    present.BackBufferHeight = side;
    present.hDeviceWindow = ctx.window;
    return check("CreateDeviceEx", api->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL,
        ctx.window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &present, nullptr, &ctx.device)) &&
        check("confirm D3D9On12", ctx.device->QueryInterface(on12_iid, &ctx.interop));
}

static bool texture9(Device9 &ctx, ComPtr<IDirect3DTexture9> &texture, HANDLE &shared)
{
    return check(shared ? "open D3D9 shared texture" : "create D3D9 shared texture",
        ctx.device->CreateTexture(side, side, 1, D3DUSAGE_RENDERTARGET,
                                  format, D3DPOOL_DEFAULT, &texture, &shared)) && shared;
}

static bool read_pixel(Device9 &ctx, IDirect3DSurface9 *surface, uint32_t expected)
{
    ComPtr<IDirect3DSurface9> staging;
    if (!check("create D3D9 readback", ctx.device->CreateOffscreenPlainSurface(
                  side, side, format, D3DPOOL_SYSTEMMEM, &staging, nullptr)) ||
        !check("D3D9 GetRenderTargetData", ctx.device->GetRenderTargetData(surface, staging.Get())))
        return false;
    D3DLOCKED_RECT rect = {};
    if (!check("lock D3D9 readback", staging->LockRect(&rect, nullptr, D3DLOCK_READONLY)))
        return false;
    const auto *row = reinterpret_cast<const uint32_t *>(
        static_cast<const char *>(rect.pBits) + (side / 2) * rect.Pitch);
    const uint32_t pixel = row[side / 2];
    staging->UnlockRect();
    if (pixel != expected)
        printf("FAIL D3D9 pixel actual=%08x expected=%08x\n", pixel, expected);
    return pixel == expected;
}

static uint32_t color(UINT index)
{
    return index % 2 ? 0xffc03010 : 0xff2050d0;
}

static std::wstring event_name(DWORD pid, const wchar_t *suffix);

static bool start_legacy_consumer(const wchar_t *peer, HANDLE shared, Handle &child)
{
    auto command = L"\"" + std::wstring(peer) + L"\" --consume " +
        std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(reinterpret_cast<uintptr_t>(shared));
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info = {};
    if (!CreateProcessW(peer, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info))
        return check("start D3D9 consumer", HRESULT_FROM_WIN32(GetLastError()));
    child.value = info.hProcess;
    CloseHandle(info.hThread);
    return true;
}

static bool d3d11_handoff(Device9 &consumer, HANDLE shared, IDirect3DSurface9 *surface,
                          const wchar_t *peer = nullptr)
{
    ComPtr<ID3D11Device> producer;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11Query> query;
    const D3D11_QUERY_DESC query_desc = {D3D11_QUERY_EVENT, 0};
    if (!check("create D3D11 producer", D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            0, nullptr, 0, D3D11_SDK_VERSION, &producer, nullptr, &context)))
        return false;
    ComPtr<IDirect3DTexture9> opened9;
    ComPtr<IDirect3DSurface9> surface9;
    if (shared) {
        if (!check("D3D11 open D3D9 texture", producer->OpenSharedResource(shared, IID_PPV_ARGS(&texture))))
            return false;
    } else {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = desc.Height = side;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        ComPtr<IDXGIResource> resource;
        if (!check("create D3D11 legacy texture", producer->CreateTexture2D(&desc, nullptr, &texture)) ||
            !check("find legacy DXGI resource", texture.As(&resource)) ||
            !check("export D3D11 legacy handle", resource->GetSharedHandle(&shared)))
            return false;
        if (!peer) {
            if (!texture9(consumer, opened9, shared) ||
                !check("get opened D3D9 surface", opened9->GetSurfaceLevel(0, &surface9)))
                return false;
            surface = surface9.Get();
        }
    }
    if (!check("create D3D11 RTV", producer->CreateRenderTargetView(texture.Get(), nullptr, &target)) ||
        !check("create D3D11 event query", producer->CreateQuery(&query_desc, &query)))
        return false;

    Handle request{}, ready{}, child{};
    if (peer) {
        const DWORD pid = GetCurrentProcessId();
        request.value = CreateEventW(nullptr, FALSE, FALSE, event_name(pid, L"-request").c_str());
        ready.value = CreateEventW(nullptr, FALSE, FALSE, event_name(pid, L"-ready").c_str());
        if (!request.value || !ready.value || !start_legacy_consumer(peer, shared, child))
            return false;
    }
    for (UINT i = 0; i < iterations; ++i) {
        const uint32_t pixel = color(i);
        const FLOAT rgba[] = {(pixel & 255) / 255.f, ((pixel >> 8) & 255) / 255.f,
                              ((pixel >> 16) & 255) / 255.f, 1.0f};
        context->ClearRenderTargetView(target.Get(), rgba);
        context->End(query.Get());
        context->Flush();
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        HRESULT hr;
        while ((hr = context->GetData(query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE &&
               GetTickCount64() < deadline)
            Sleep(1);
        if (hr != S_OK)
            return check("D3D11 producer query", hr == S_FALSE ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : hr);
        if (peer) {
            const HANDLE wait[] = {ready.value, child.value};
            if (!SetEvent(request.value) ||
                WaitForMultipleObjects(ARRAYSIZE(wait), wait, FALSE, timeout_ms * 2) != WAIT_OBJECT_0) {
                printf("FAIL D3D9 consumer handoff %u\n", i + 1);
                return false;
            }
        } else if (!read_pixel(consumer, surface, pixel)) {
            return false;
        }
    }
    if (peer) {
        DWORD code = 1;
        if (WaitForSingleObject(child.value, timeout_ms) != WAIT_OBJECT_0 ||
            !GetExitCodeProcess(child.value, &code) || code)
            return false;
    }
    printf("PASS D3D11 to D3D9On12 synchronized handoffs=%u\n", iterations);
    return true;
}

static std::wstring event_name(DWORD pid, const wchar_t *suffix)
{
    return L"Local\\vgpu-d3d9on12-" + std::to_wstring(pid) + suffix;
}

static bool d3d9_consumer(DWORD parent, HANDLE shared)
{
    Handle request{OpenEventW(SYNCHRONIZE, FALSE, event_name(parent, L"-request").c_str())};
    Handle ready{OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name(parent, L"-ready").c_str())};
    Device9 ctx;
    ComPtr<IDirect3DTexture9> texture;
    ComPtr<IDirect3DSurface9> surface;
    if (!request.value || !ready.value || !init(ctx) || !texture9(ctx, texture, shared) ||
        !check("consumer surface", texture->GetSurfaceLevel(0, &surface)))
        return false;
    for (UINT i = 0; i < iterations; ++i) {
        if (WaitForSingleObject(request.value, timeout_ms) != WAIT_OBJECT_0 ||
            !read_pixel(ctx, surface.Get(), color(i)) || !SetEvent(ready.value))
            return false;
    }
    return true;
}

static bool fill9(Device9 &ctx, IDirect3DSurface9 *surface, IDirect3DQuery9 *query, uint32_t pixel)
{
    const D3DCOLOR fill = D3DCOLOR_XRGB(pixel & 255, (pixel >> 8) & 255, (pixel >> 16) & 255);
    if (!check("producer ColorFill", ctx.device->ColorFill(surface, nullptr, fill)) ||
        !check("issue D3D9 event query", query->Issue(D3DISSUE_END)))
        return false;

    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    HRESULT hr;
    while ((hr = query->GetData(nullptr, 0, D3DGETDATA_FLUSH)) == S_FALSE &&
           GetTickCount64() < deadline)
        Sleep(1);
    if (hr != S_OK)
        return check("D3D9 producer query", hr == S_FALSE ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : hr);
    return true;
}

static bool d3d9_to_d3d11(Device9 &producer, HANDLE shared, IDirect3DSurface9 *source)
{
    ComPtr<IDirect3DQuery9> query;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> texture, staging;
    if (!check("create D3D9 event query", producer.device->CreateQuery(D3DQUERYTYPE_EVENT, &query)) ||
        !check("create D3D11 consumer", D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)) ||
        !check("D3D11 open D3D9 texture", device->OpenSharedResource(shared, IID_PPV_ARGS(&texture))))
        return false;

    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (desc.Width != side || desc.Height != side || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
        puts("FAIL D3D9 texture descriptor in D3D11");
        return false;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!check("create D3D11 staging texture", device->CreateTexture2D(&desc, nullptr, &staging)))
        return false;

    for (UINT i = 0; i < iterations; ++i) {
        const uint32_t expected = color(i);
        if (!fill9(producer, source, query.Get(), expected))
            return false;
        context->CopyResource(staging.Get(), texture.Get());
        D3D11_MAPPED_SUBRESOURCE view = {};
        if (!check("map D3D11 staging texture", context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &view)))
            return false;
        const auto *row = reinterpret_cast<const uint32_t *>(static_cast<char *>(view.pData) + (side / 2) * view.RowPitch);
        const auto actual = row[side / 2];
        context->Unmap(staging.Get(), 0);
        if (actual != expected) {
            printf("FAIL D3D11 pixel actual=%08x expected=%08x\n", actual, expected);
            return false;
        }
    }
    printf("PASS D3D9On12 to D3D11 synchronized handoffs=%u\n", iterations);
    return true;
}

static bool d3d9_producer(DWORD parent, HANDLE shared)
{
    Handle request{OpenEventW(SYNCHRONIZE, FALSE, event_name(parent, L"-request").c_str())};
    Handle ready{OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name(parent, L"-ready").c_str())};
    Device9 ctx;
    ComPtr<IDirect3DTexture9> texture;
    ComPtr<IDirect3DSurface9> surface;
    ComPtr<IDirect3DQuery9> query;
    if (!request.value || !ready.value || !init(ctx) || !texture9(ctx, texture, shared) ||
        !check("producer surface", texture->GetSurfaceLevel(0, &surface)) ||
        !check("create D3D9 event query", ctx.device->CreateQuery(D3DQUERYTYPE_EVENT, &query)))
        return false;

    for (UINT i = 0; i < iterations; ++i) {
        if (WaitForSingleObject(request.value, timeout_ms) != WAIT_OBJECT_0)
            return false;
        const uint32_t pixel = color(i);
        if (!fill9(ctx, surface.Get(), query.Get(), pixel))
            return false;
        if (!SetEvent(ready.value))
            return false;
    }
    return true;
}

static bool cross_process(Device9 &consumer, HANDLE shared, IDirect3DSurface9 *surface, const wchar_t *peer)
{
    const DWORD parent = GetCurrentProcessId();
    Handle request{CreateEventW(nullptr, FALSE, FALSE, event_name(parent, L"-request").c_str())};
    Handle ready{CreateEventW(nullptr, FALSE, FALSE, event_name(parent, L"-ready").c_str())};
    wchar_t image[MAX_PATH];
    if (!request.value || !ready.value || !GetModuleFileNameW(nullptr, image, ARRAYSIZE(image)))
        return false;
    if (!peer)
        peer = image;
    auto command = L"\"" + std::wstring(peer) + L"\" --produce " + std::to_wstring(parent) +
        L" " + std::to_wstring(reinterpret_cast<uintptr_t>(shared));
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info = {};
    if (!CreateProcessW(peer, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info))
        return check("start D3D9 producer", HRESULT_FROM_WIN32(GetLastError()));

    Handle child{info.hProcess};
    CloseHandle(info.hThread);
    const HANDLE wait[] = {ready.value, child.value};
    for (UINT i = 0; i < iterations; ++i) {
        if (!SetEvent(request.value) ||
            WaitForMultipleObjects(ARRAYSIZE(wait), wait, FALSE, timeout_ms * 2) != WAIT_OBJECT_0 ||
            !read_pixel(consumer, surface, color(i))) {
            printf("FAIL cross-process D3D9 handoff %u\n", i + 1);
            return false;
        }
    }
    DWORD code = 1;
    if (WaitForSingleObject(child.value, timeout_ms) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.value, &code) || code) {
        puts("FAIL D3D9 producer teardown");
        return false;
    }
    printf("PASS cross-process D3D9On12 synchronized handoffs=%u\n", iterations);
    return true;
}

static bool returned_resource_wait(Device9 &ctx)
{
    ComPtr<IDirect3DTexture9> texture;
    ComPtr<IDirect3DSurface9> surface;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> gate, returned;
    ComPtr<ID3D12Resource> backing;
    const D3D12_COMMAND_QUEUE_DESC queue_desc = {};
    if (!check("create private D3D9 texture", ctx.device->CreateTexture(
                    side, side, 1, D3DUSAGE_RENDERTARGET, format, D3DPOOL_DEFAULT, &texture, nullptr)) ||
        !check("get private D3D9 surface", texture->GetSurfaceLevel(0, &surface)) ||
        !check("initialize D3D9 texture", ctx.device->ColorFill(surface.Get(), nullptr, D3DCOLOR_XRGB(7, 19, 53))) ||
        !check("get D3D9On12 backing device", ctx.interop->GetD3D12Device(IID_PPV_ARGS(&device))) ||
        !check("create return queue", device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
        !check("create gate fence", device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
        !check("create return fence", device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&returned))))
        return false;

    if (!check("unwrap D3D9 texture", ctx.interop->UnwrapUnderlyingResource(
            texture.Get(), queue.Get(), IID_PPV_ARGS(&backing))))
        return false;

    UINT64 value = 1;
    ID3D12Fence *return_fence = returned.Get();
    if (!check("hold D3D12 return queue", queue->Wait(gate.Get(), 1)) ||
        !check("queue D3D12 return signal", queue->Signal(returned.Get(), value)) ||
        !check("return D3D9 texture with a pending fence", ctx.interop->ReturnUnderlyingResource(
                  texture.Get(), 1, &value, &return_fence))) {
        gate->Signal(1);
        return false;
    }

    if (returned->GetCompletedValue() != 0) {
        gate->Signal(1);
        puts("FAIL producer did not remain held");
        return false;
    }

    Handle start{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!start.value) {
        gate->Signal(1);
        return false;
    }
    struct Release {
        ID3D12Fence *gate;
        HANDLE start;
        HRESULT result;
    } release{gate.Get(), start.value, E_FAIL};
    // Use a Windows worker so the producer can advance while the D3D9 DDI is blocked.
    struct Worker {
        static DWORD WINAPI run(void *arg) {
            auto *state = static_cast<Release *>(arg);
            if (WaitForSingleObject(state->start, timeout_ms) == WAIT_OBJECT_0)
                Sleep(300);
            state->result = state->gate->Signal(1);
            return 0;
        }
    };
    Handle worker{CreateThread(nullptr, 0, Worker::run, &release, 0, nullptr)};
    if (!worker.value) {
        gate->Signal(1);
        return false;
    }

    puts("D3D9 readback with the return fence held");
    SetEvent(start.value);
    const bool pixel_ok = read_pixel(ctx, surface.Get(), 0xff351307);
    const bool ordered = returned->GetCompletedValue() == value;
    WaitForSingleObject(worker.value, INFINITE);
    if (!check("release D3D12 gate", release.result) || !ordered || !pixel_ok) {
        printf("FAIL D3D9On12 return wait ordered=%d pixel=%d\n", ordered, pixel_ok);
        return false;
    }
    puts("PASS D3D9On12 readback waited for the returned-resource fence");
    return true;
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 4 && !wcscmp(argv[1], L"--produce")) {
        return d3d9_producer(wcstoul(argv[2], nullptr, 10),
            reinterpret_cast<HANDLE>(wcstoull(argv[3], nullptr, 10))) ? 0 : 1;
    }

    if (argc == 4 && !wcscmp(argv[1], L"--consume")) {
        return d3d9_consumer(wcstoul(argv[2], nullptr, 10),
            reinterpret_cast<HANDLE>(wcstoull(argv[3], nullptr, 10))) ? 0 : 1;
    }
    if ((argc == 2 || argc == 3) && !wcscmp(argv[1], L"--d3d11-owned")) {
        Device9 consumer;
        const wchar_t *peer = argc == 3 ? argv[2] : nullptr;
        return (peer || init(consumer)) && d3d11_handoff(consumer, nullptr, nullptr, peer) ? 0 : 1;
    }

    Device9 ctx;
    if (!init(ctx))
        return 1;
    if (argc == 2 && !wcscmp(argv[1], L"--return-wait"))
        return returned_resource_wait(ctx) ? 0 : 1;

    HANDLE shared = nullptr;
    ComPtr<IDirect3DTexture9> texture;
    ComPtr<IDirect3DSurface9> surface;
    if (!texture9(ctx, texture, shared) || !check("consumer surface", texture->GetSurfaceLevel(0, &surface)))
        return 1;
    if (argc == 2 && !wcscmp(argv[1], L"--trace-create")) {
        puts("PASS D3D9On12 created legacy shared texture");
        return 0;
    }
    if (argc == 2 && !wcscmp(argv[1], L"--d3d11"))
        return d3d11_handoff(ctx, shared, surface.Get()) ? 0 : 1;
    if (argc == 2 && !wcscmp(argv[1], L"--to-d3d11"))
        return d3d9_to_d3d11(ctx, shared, surface.Get()) ? 0 : 1;
    if ((argc == 2 || argc == 3) && !wcscmp(argv[1], L"--cross-process"))
        return cross_process(ctx, shared, surface.Get(), argc == 3 ? argv[2] : nullptr) ? 0 : 1;
    return 2;
}
