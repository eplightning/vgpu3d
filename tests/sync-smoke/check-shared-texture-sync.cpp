/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <cstring>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cwchar>

using Microsoft::WRL::ComPtr;
constexpr UINT side = 32;
constexpr DWORD wait_ms = 5000;

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};

struct Graphics {
    ComPtr<ID3D11Device1> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIKeyedMutex> mutex;
};

struct SharedFence {
    ComPtr<ID3D11DeviceContext4> context;
    ComPtr<ID3D11Fence> fence;
};

static bool status(const char *stage, HRESULT hr, HRESULT expected = S_OK)
{
    printf("%s: 0x%08lx%s\n", stage, static_cast<unsigned long>(hr),
           hr == expected ? "" : " (unexpected)");
    return hr == expected;
}

static bool init(Graphics &g, const wchar_t *dll)
{
    auto create = D3D11CreateDevice;
    if (wcscmp(dll, L"-")) {
        const HMODULE module = LoadLibraryExW(dll, nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module)
            return status("Load DXVK", HRESULT_FROM_WIN32(GetLastError()));
        create = reinterpret_cast<decltype(create)>(
            reinterpret_cast<void *>(GetProcAddress(module, "D3D11CreateDevice")));
        if (!create)
            return status("Resolve DXVK D3D11CreateDevice", HRESULT_FROM_WIN32(GetLastError()));
        printf("DXVK D3D11: %ls\n", dll);
    }
    ComPtr<ID3D11Device> device;
    if (!status("D3D11CreateDevice", create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &g.context)) ||
        !status("Query ID3D11Device1", device.As(&g.device)))
        return false;

#ifdef _WIN64
    constexpr wchar_t venus_name[] = L"vulkan_virtio.dll";
#else
    constexpr wchar_t venus_name[] = L"vulkan_virtio32.dll";
#endif
    wchar_t path[MAX_PATH];
    const HMODULE venus = GetModuleHandleW(venus_name);
    if (!venus || !GetModuleFileNameW(venus, path, ARRAYSIZE(path))) {
        puts("VirtIO Venus ICD did not load");
        return false;
    }
    printf("Venus ICD: %ls\n", path);
    return true;
}

enum FenceControl : unsigned {
    FenceCpuWait = 1,
    FenceDrainProducer = 2,
    KeyedCopyWrite = 4,
    KeyedDrawWrite = 8,
    KeyedDispatchWrite = 16,
    LegacyShare = 32,
    TypelessViews = 64,
    MixedViews = 128,
    BgraViews = 256,
};

static void trace_stage(const char *stage);

static bool compile_shader(const char *source, const char *target, bool red, ComPtr<ID3DBlob> &bytecode)
{
    static const HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");
    static const auto compile = module ? reinterpret_cast<pD3DCompile>(
        reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile"))) : nullptr;
    if (!compile) {
        puts("Could not load D3DCompile");
        return false;
    }
    const D3D_SHADER_MACRO macros[] = {{"RED", red ? "1" : "0"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = compile(source, std::strlen(source), nullptr, macros, nullptr, "main", target,
                               D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &bytecode, &errors);
    if (FAILED(hr) && errors)
        puts(static_cast<const char *>(errors->GetBufferPointer()));
    return status(target, hr);
}

static bool bind_draw(Graphics &g, bool red)
{
    static constexpr auto vs_source = R"(
        float4 main(uint id : SV_VertexID) : SV_Position {
            return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
        })";
    static constexpr auto ps_source = R"(
        float4 main() : SV_Target0 {
            return float4(RED, 0.0, 1 - RED, 1.0);
        })";
    ComPtr<ID3DBlob> vs_code, ps_code;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11RenderTargetView> view;
    if (!compile_shader(vs_source, "vs_5_0", red, vs_code) ||
        !compile_shader(ps_source, "ps_5_0", red, ps_code) ||
        !status("Create vertex shader", g.device->CreateVertexShader(vs_code->GetBufferPointer(),
                 vs_code->GetBufferSize(), nullptr, &vs)) ||
        !status("Create pixel shader", g.device->CreatePixelShader(ps_code->GetBufferPointer(),
                 ps_code->GetBufferSize(), nullptr, &ps)) ||
        !status("Create shared render target", g.device->CreateRenderTargetView(g.texture.Get(), nullptr, &view)))
        return false;

    const D3D11_VIEWPORT viewport = {0, 0, float(side), float(side), 0, 1};
    ID3D11RenderTargetView *target = view.Get();
    g.context->RSSetViewports(1, &viewport);
    g.context->OMSetRenderTargets(1, &target, nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    return true;
}

static bool paint_draw(Graphics &g, bool red, bool trace_boundary = false)
{
    if (!bind_draw(g, red))
        return false;
    trace_stage("draw into keyed texture");
    if (trace_boundary)
        fputs("Private draw begin\n", stderr);
    g.context->Draw(3, 0);
    if (trace_boundary)
        fputs("Private draw end\n", stderr);
    g.context->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

static bool paint_dispatch(Graphics &g, bool red)
{
    static constexpr auto source = R"(
        RWTexture2D<float4> target : register(u0);
        [numthreads(8, 8, 1)]
        void main(uint3 id : SV_DispatchThreadID) {
            target[id.xy] = float4(RED, 0.0, 1 - RED, 1.0);
        })";
    ComPtr<ID3DBlob> code;
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11UnorderedAccessView> view;
    if (!compile_shader(source, "cs_5_0", red, code) ||
        !status("Create compute shader", g.device->CreateComputeShader(code->GetBufferPointer(),
                 code->GetBufferSize(), nullptr, &shader)) ||
        !status("Create shared UAV", g.device->CreateUnorderedAccessView(g.texture.Get(), nullptr, &view)))
        return false;

    ID3D11UnorderedAccessView *target = view.Get();
    g.context->CSSetShader(shader.Get(), nullptr, 0);
    g.context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    trace_stage("dispatch into keyed texture");
    g.context->Dispatch(side / 8, side / 8, 1);
    target = nullptr;
    g.context->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
    return true;
}

static bool paint(Graphics &g, bool red, unsigned control)
{
    if (control & MixedViews)
        return red ? paint_draw(g, true) : paint_dispatch(g, false);
    if (control & TypelessViews) {
        D3D11_RENDER_TARGET_VIEW_DESC rt = {};
        rt.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rt.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> target;
        ComPtr<ID3D11UnorderedAccessView> storage;
        if (!status("Create UNORM RTV", g.device->CreateRenderTargetView(g.texture.Get(), &rt, &target)) ||
            !status("Create UINT UAV", g.device->CreateUnorderedAccessView(g.texture.Get(), &uav, &storage)))
            return false;
        if (red) {
            const float color[] = {1, 0, 0, 1};
            g.context->ClearRenderTargetView(target.Get(), color);
        } else {
            const UINT color[] = {0, 0, 255, 255};
            g.context->ClearUnorderedAccessViewUint(storage.Get(), color);
        }
        return true;
    }
    if (control & KeyedDrawWrite)
        return paint_draw(g, red);
    if (control & KeyedDispatchWrite)
        return paint_dispatch(g, red);
    if (control & KeyedCopyWrite) {
        D3D11_TEXTURE2D_DESC desc;
        g.texture->GetDesc(&desc);
        desc.MiscFlags = desc.BindFlags = 0;
        std::array<uint32_t, side * side> pixels;
        pixels.fill(red ? 0xffff0000u : 0xff0000ffu);
        const D3D11_SUBRESOURCE_DATA data = {pixels.data(), side * sizeof(uint32_t), 0};
        ComPtr<ID3D11Texture2D> source;
        if (!status("Create private source texture", g.device->CreateTexture2D(&desc, &data, &source)))
            return false;
        g.context->CopyResource(g.texture.Get(), source.Get());
        return true;
    }
    ComPtr<ID3D11RenderTargetView> view;
    if (!status("Create render target view", g.device->CreateRenderTargetView(g.texture.Get(), nullptr, &view)))
        return false;
    const float color[] = {red ? 1.f : 0.f, 0.f, red ? 0.f : 1.f, 1.f};
    g.context->ClearRenderTargetView(view.Get(), color);
    return true;
}

static bool verify(Graphics &g, bool red)
{
    D3D11_TEXTURE2D_DESC desc;
    g.texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> readback;
    if (!status("Create readback", g.device->CreateTexture2D(&desc, nullptr, &readback)))
        return false;
    g.context->CopyResource(readback.Get(), g.texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (!status("Map readback", g.context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    const bool rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    const UINT32 expected = (red != rgba) ? 0xffff0000u : 0xff0000ffu;
    bool valid = true;
    for (UINT y = 0; y < side && valid; ++y) {
        const auto *row = reinterpret_cast<const UINT32 *>(
            static_cast<const BYTE *>(mapped.pData) + y * mapped.RowPitch);
        for (UINT x = 0; x < side; ++x) {
            if (row[x] != expected) {
                printf("Pixel (%u,%u): expected %08x, got %08x\n", x, y, expected, row[x]);
                valid = false;
                break;
            }
        }
    }
    g.context->Unmap(readback.Get(), 0);
    return valid;
}

static bool drain(Graphics &g)
{
    D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
    ComPtr<ID3D11Query> query;
    if (!status("Create control query", g.device->CreateQuery(&desc, &query)))
        return false;
    g.context->End(query.Get());
    g.context->Flush();
    const ULONGLONG start = GetTickCount64();
    HRESULT hr;
    do {
        hr = g.context->GetData(query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr != S_FALSE)
            break;
        Sleep(1);
    } while (GetTickCount64() - start < wait_ms);
    return status("Control GPU completion", hr);
}

static bool release_key(Graphics &g, const char *stage, UINT64 key)
{
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    fprintf(stderr, "%s begin pid=%lu qpc=%lld\n", stage,
            static_cast<unsigned long>(GetCurrentProcessId()), ticks.QuadPart);
    trace_stage(stage);
    HRESULT hr = g.mutex->ReleaseSync(key);
    trace_stage("ReleaseSync returned");
    QueryPerformanceCounter(&ticks);
    fprintf(stderr, "%s end pid=%lu qpc=%lld\n", stage,
            static_cast<unsigned long>(GetCurrentProcessId()), ticks.QuadPart);
    return status(stage, hr);
}

static bool open_fence(Graphics &g, SharedFence &sync, HANDLE shared, const SECURITY_ATTRIBUTES *inherit,
                       HANDLE *exported)
{
    ComPtr<ID3D11Device5> device;
    if (!status("Query ID3D11Device5", g.device.As(&device)) ||
        !status("Query ID3D11DeviceContext4", g.context.As(&sync.context)))
        return false;
    if (shared)
        return status("Open shared D3D11 fence", device->OpenSharedFence(shared, IID_PPV_ARGS(&sync.fence)));
    return status("Create shared D3D11 fence", device->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                  IID_PPV_ARGS(&sync.fence))) &&
           status("Export shared D3D11 fence", sync.fence->CreateSharedHandle(inherit, GENERIC_ALL, nullptr, exported));
}

static void trace_stage(const char *stage)
{
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    char message[192];
    snprintf(message, sizeof(message), "VGPU_PHASE %s pid=%lu qpc=%lld\n", stage,
             static_cast<unsigned long>(GetCurrentProcessId()), ticks.QuadPart);
    OutputDebugStringA(message);
}

static bool wait_fence(SharedFence &sync, UINT64 value, unsigned control)
{
    trace_stage("before shared fence wait");
    if (!(control & FenceCpuWait))
        return status("Queue shared GPU fence wait", sync.context->Wait(sync.fence.Get(), value));
    Handle event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!event.value || !status("Register shared fence CPU event", sync.fence->SetEventOnCompletion(value, event.value)))
        return false;
    const DWORD waited = WaitForSingleObject(event.value, wait_ms);
    const UINT64 completed = sync.fence->GetCompletedValue();
    printf("CPU fence wait=%lu completed=%llu requested=%llu\n", static_cast<unsigned long>(waited),
           static_cast<unsigned long long>(completed), static_cast<unsigned long long>(value));
    return waited == WAIT_OBJECT_0 && completed >= value && completed != UINT64_MAX;
}

static bool signal_fence(Graphics &g, SharedFence &sync, UINT64 value, unsigned control)
{
    if ((control & FenceDrainProducer) && !drain(g))
        return false;
    trace_stage("before shared fence signal");
    if (!status("Queue shared GPU fence signal", sync.context->Signal(sync.fence.Get(), value)))
        return false;
    g.context->Flush();
    trace_stage("after shared fence flush");
    return true;
}

static bool consume(bool keyed, bool drain_keyed, const wchar_t *dll, HANDLE shared, HANDLE ready, HANDLE release,
                    HANDLE shared_fence, unsigned fence_control)
{
    Graphics g;
    SharedFence sync;
    if (!init(g, dll))
        return false;
    if (fence_control & LegacyShare) {
        if (!status("Consumer open legacy texture", g.device->OpenSharedResource(shared, IID_PPV_ARGS(&g.texture))))
            return false;
    } else if (!status("Consumer open NT texture", g.device->OpenSharedResource1(shared, IID_PPV_ARGS(&g.texture)))) {
        return false;
    }
    trace_stage("consumer before held acquire");
    if (keyed && (!status("Consumer query keyed mutex", g.texture.As(&g.mutex)) ||
                  !status("Consumer acquire held key 1", g.mutex->AcquireSync(1, 80), WAIT_TIMEOUT)))
        return false;
    if (shared_fence) {
        if (!open_fence(g, sync, shared_fence, nullptr, nullptr))
            return false;
        if (!(fence_control & FenceCpuWait) && !wait_fence(sync, 1, fence_control))
            return false;
    }
    if (!SetEvent(ready))
        return false;
    if (keyed) {
        trace_stage("consumer before acquire key 1");
        if (!status("Consumer acquire released key 1", g.mutex->AcquireSync(1, wait_ms)))
            return false;
        trace_stage("consumer after acquire key 1");
    } else if (!shared_fence && WaitForSingleObject(release, wait_ms) != WAIT_OBJECT_0) {
        puts("Consumer timed out waiting for control publication");
        return false;
    }
    if (shared_fence && (fence_control & FenceCpuWait) && !wait_fence(sync, 1, fence_control))
        return false;
    trace_stage("consumer before readback");
    const bool pixels = verify(g, true);
    if (shared_fence)
        printf("Consumer shared fence at readback return: %llu\n",
               static_cast<unsigned long long>(sync.fence->GetCompletedValue()));
    trace_stage("consumer after readback");
    if (!pixels || !paint(g, false, fence_control))
        return false;
    if (shared_fence && !signal_fence(g, sync, 2, fence_control))
        return false;
    return (shared_fence || (keyed && !drain_keyed) || drain(g)) &&
        (!keyed || release_key(g, "Consumer release key 2", 2)) &&
        SetEvent(ready) && WaitForSingleObject(release, wait_ms) == WAIT_OBJECT_0;
}

static bool wait_peer(HANDLE event, HANDLE process)
{
    HANDLE handles[] = {event, process};
    const DWORD ret = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, wait_ms);
    if (ret != WAIT_OBJECT_0)
        printf("Waiting for consumer returned %lu\n", static_cast<unsigned long>(ret));
    return ret == WAIT_OBJECT_0;
}

static bool produce(bool keyed, bool drain_keyed, bool fenced, const wchar_t *dll, const wchar_t *peer,
                    const wchar_t *peer_dll, unsigned fence_control, bool &skipped)
{
    Graphics g;
    SharedFence sync;
    if (!init(g, dll))
        return false;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = desc.Height = side;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    const bool dispatch = fence_control & (KeyedDispatchWrite | MixedViews | TypelessViews);
    desc.Format = dispatch ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (fence_control & BgraViews) {
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        UINT support = 0;
        if (!status("Check BGRA8 support", g.device->CheckFormatSupport(desc.Format, &support)))
            return false;
        if (!(support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW)) {
            skipped = true;
            puts("SKIP: BGRA8 typed UAV unavailable");
            return false;
        }
    }
    if (fence_control & TypelessViews)
        desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (dispatch)
        desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
    const bool legacy = fence_control & LegacyShare;
    desc.MiscFlags = keyed ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED;
    if (!legacy)
        desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    Handle exported, shared;
    HANDLE peer_handle = nullptr;
    if (!status("Producer create texture", g.device->CreateTexture2D(&desc, nullptr, &g.texture)))
        return false;
    if (legacy) {
        ComPtr<IDXGIResource> resource;
        if (!status("Producer query legacy resource", g.texture.As(&resource)) ||
            !status("Producer get legacy handle", resource->GetSharedHandle(&peer_handle)))
            return false;
    } else {
        ComPtr<IDXGIResource1> resource;
        if (!status("Producer query shared resource", g.texture.As(&resource)) ||
            !status("Producer export NT handle", resource->CreateSharedHandle(nullptr,
                     DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &exported.value)))
            return false;
        const HANDLE self = GetCurrentProcess();
        if (!DuplicateHandle(self, exported.value, self, &shared.value, 0, TRUE, DUPLICATE_SAME_ACCESS))
            return status("Make a transferable NT handle", HRESULT_FROM_WIN32(GetLastError()));
        peer_handle = shared.value;
    }
    if (keyed && (!status("Producer query keyed mutex", g.texture.As(&g.mutex)) ||
                  !status("Producer acquire initial key 0", g.mutex->AcquireSync(0, wait_ms))))
        return false;

    Handle ready{CreateEventW(&inherit, FALSE, FALSE, nullptr)};
    Handle release{CreateEventW(&inherit, FALSE, FALSE, nullptr)};
    if (!ready.value || !release.value)
        return status("Create peer events", HRESULT_FROM_WIN32(GetLastError()));

    Handle shared_fence;
    if (fenced && !open_fence(g, sync, nullptr, &inherit, &shared_fence.value))
        return false;
    wchar_t command[3 * MAX_PATH];
    const int length = swprintf(command, ARRAYSIZE(command), L"\"%ls\" --consumer %u %u \"%ls\" %llu %llu %llu %llu %u",
        peer, unsigned(keyed), unsigned(drain_keyed), peer_dll,
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(peer_handle)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(ready.value)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(release.value)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(shared_fence.value)), fence_control);
    if (length < 0 || size_t(length) >= ARRAYSIZE(command))
        return false;
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child = {};
    if (!CreateProcessW(peer, command, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &child))
        return status("Start consumer", HRESULT_FROM_WIN32(GetLastError()));
    Handle process{child.hProcess};
    CloseHandle(child.hThread);
    bool valid = wait_peer(ready.value, process.value);
    bool held_ok = true;
    if (valid && fenced) {
        HANDLE handles[] = {ready.value, process.value};
        const DWORD held = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 200);
        printf("Consumer while fence 1 is held: %s (0x%08lx)\n",
               held == WAIT_TIMEOUT ? "pending" : held == WAIT_OBJECT_0 + 1 ? "exited" : "unexpected progress",
               static_cast<unsigned long>(held));
        held_ok = held == WAIT_TIMEOUT;
    }
    trace_stage("producer before last clear");
    valid = valid && paint(g, true, fence_control);
    if (valid && fenced) {
        valid = signal_fence(g, sync, 1, fence_control);
    } else if (valid) {
        valid = ((keyed && !drain_keyed) || drain(g)) &&
            (keyed ? release_key(g, "Producer release key 1", 1) : SetEvent(release.value));
    }
    valid = valid &&
        wait_peer(ready.value, process.value) &&
        (!keyed || status("Producer acquire returned key 2", g.mutex->AcquireSync(2, wait_ms))) &&
        (!fenced || wait_fence(sync, 2, fence_control)) &&
        verify(g, false) && (!keyed || release_key(g, "Producer release returned key", 0));
    SetEvent(release.value);
    if (WaitForSingleObject(process.value, wait_ms) != WAIT_OBJECT_0) {
        puts("Consumer did not exit within the timeout");
        TerminateProcess(process.value, 1);
        WaitForSingleObject(process.value, wait_ms);
        return false;
    }
    DWORD child_exit;
    if (!GetExitCodeProcess(process.value, &child_exit))
        return false;
    printf("ConsumerExit=%lu\n", static_cast<unsigned long>(child_exit));
    return held_ok && valid && child_exit == 0;
}

static HANDLE parse_handle(const wchar_t *number)
{
    return reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(wcstoull(number, nullptr, 10)));
}

static bool draw_with_idle_shared_texture()
{
    Graphics g;
    if (!init(g, L"-"))
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = side;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> idle;
    if (!status("Create idle shared keyed texture", g.device->CreateTexture2D(&desc, nullptr, &idle)))
        return false;

    desc.MiscFlags = 0;
    if (!status("Create private draw target", g.device->CreateTexture2D(&desc, nullptr, &g.texture)))
        return false;
    return paint_draw(g, true, true) && verify(g, true);
}

static bool keyed_draw_burst(int draws)
{
    Graphics g;
    if (!init(g, L"-"))
        return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = side;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    if (!status("Create keyed draw target", g.device->CreateTexture2D(&desc, nullptr, &g.texture)) ||
        !status("Query keyed mutex", g.texture.As(&g.mutex)) ||
        !status("Acquire keyed draw target", g.mutex->AcquireSync(0, wait_ms)) ||
        !bind_draw(g, true))
        return false;

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> readback;
    if (!status("Create burst readback", g.device->CreateTexture2D(&desc, nullptr, &readback)))
        return false;

    constexpr int batches = 16;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    LONGLONG total_draw_ticks = 0, total_batch_ticks = 0;
    ULONG64 cycles_start, cycles_end;
    for (int batch = -1; batch < batches; ++batch) {
        if (batch == 0 && !QueryProcessCycleTime(GetCurrentProcess(), &cycles_start))
            return false;

        LARGE_INTEGER start, submitted, completed;
        QueryPerformanceCounter(&start);
        for (int draw = 0; draw < draws; ++draw)
            g.context->Draw(3, 0);
        QueryPerformanceCounter(&submitted);
        g.context->CopyResource(readback.Get(), g.texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped;
        const HRESULT hr = g.context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr))
            return status("Map burst readback", hr);

        DWORD pixel;
        std::memcpy(&pixel, mapped.pData, sizeof(pixel));
        g.context->Unmap(readback.Get(), 0);
        QueryPerformanceCounter(&completed);
        if (pixel != 0xffff0000u) {
            printf("Burst readback expected red, got %08lx\n", static_cast<unsigned long>(pixel));
            return false;
        }

        if (batch >= 0) {
            total_draw_ticks += submitted.QuadPart - start.QuadPart;
            total_batch_ticks += completed.QuadPart - start.QuadPart;
        }
    }
    if (!QueryProcessCycleTime(GetCurrentProcess(), &cycles_end))
        return false;

    g.context->OMSetRenderTargets(0, nullptr, nullptr);
    const double us_per_tick = 1e6 / frequency.QuadPart;
    printf("KeyedBurst: batches=%d draws_per_batch=%d draw_us=%.2f batch_us=%.2f after_draw_us=%.2f process_cycles_per_batch=%llu\n",
           batches, draws, total_draw_ticks * us_per_tick / (batches * draws),
           total_batch_ticks * us_per_tick / batches,
           (total_batch_ticks - total_draw_ticks) * us_per_tick / batches,
           (cycles_end - cycles_start) / batches);
    return release_key(g, "Release keyed draw target", 1);
}

static bool check_get_dc()
{
    Graphics g;
    if (!init(g, L"-"))
        return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = side;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    ComPtr<IDXGISurface1> surface;
    if (!status("Create GDI surface", g.device->CreateTexture2D(&desc, nullptr, &g.texture)) ||
        !status("Query IDXGISurface1", g.texture.As(&surface)) ||
        !paint(g, true, 0))
        return false;

    HDC dc = nullptr;
    trace_stage("before GetDC");
    const HRESULT hr = surface->GetDC(FALSE, &dc);
    trace_stage("after GetDC");
    if (!status("GetDC", hr))
        return false;
    const COLORREF pixel = GetPixel(dc, 0, 0);
    printf("GetDC readback: %08lx\n", static_cast<unsigned long>(pixel));
    return status("ReleaseDC", surface->ReleaseDC(nullptr)) && pixel == RGB(255, 0, 0);
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 10 && !wcscmp(argv[1], L"--consumer")) {
        if (wcscmp(argv[4], L"-"))
            SetEnvironmentVariableW(L"DXVK_LOG_PATH", L"consumer");
        return consume(!wcscmp(argv[2], L"1"), !wcscmp(argv[3], L"1"), argv[4], parse_handle(argv[5]),
                       parse_handle(argv[6]), parse_handle(argv[7]), parse_handle(argv[8]),
                       static_cast<unsigned>(wcstoul(argv[9], nullptr, 10))) ? 0 : 1;
    }
    if (argc == 2 && !wcscmp(argv[1], L"--get-dc"))
        return check_get_dc() ? 0 : 1;
    if (argc == 2 && !wcscmp(argv[1], L"--idle-shared-draw")) {
        const bool pass = draw_with_idle_shared_texture();
        printf("PrivateDrawWithIdleSharedTexture: %s\n", pass ? "PASS" : "FAIL");
        return pass ? 0 : 1;
    }
    if ((argc == 2 || argc == 3) && !wcscmp(argv[1], L"--keyed-burst")) {
        if (argc == 2)
            return keyed_draw_burst(20) ? 0 : 1;
        wchar_t *end;
        const long draws = wcstol(argv[2], &end, 10);
        if (*end || draws < 1 || draws > 20)
            return 2;
        return keyed_draw_burst(static_cast<int>(draws)) ? 0 : 1;
    }
    if (argc != 5)
        return 2;
    const bool drain_keyed = !wcscmp(argv[1], L"keyed-drain");
    const bool keyed_copy = !wcscmp(argv[1], L"keyed-copy");
    const bool keyed_draw = !wcscmp(argv[1], L"keyed-draw");
    const bool keyed_dispatch = !wcscmp(argv[1], L"keyed-dispatch");
    const bool typeless = !wcscmp(argv[1], L"keyed-typeless");
    const bool bgra = !wcscmp(argv[1], L"keyed-bgra");
    const bool mixed = bgra || !wcscmp(argv[1], L"keyed-mixed");
    const bool keyed = typeless || mixed || keyed_copy || keyed_draw || keyed_dispatch || drain_keyed || !wcscmp(argv[1], L"keyed");
    const bool cpu_wait = !wcscmp(argv[1], L"fence-cpu-wait") || !wcscmp(argv[1], L"fence-drain-cpu-wait");
    const bool drain_producer = !wcscmp(argv[1], L"fence-drain") || !wcscmp(argv[1], L"fence-drain-cpu-wait");
    const bool fenced = cpu_wait || drain_producer || !wcscmp(argv[1], L"fence");
    const bool legacy = !wcscmp(argv[1], L"legacy");
    const unsigned fence_control = (legacy ? unsigned(LegacyShare) : 0) |
                                   (cpu_wait ? unsigned(FenceCpuWait) : 0) |
                                   (drain_producer ? unsigned(FenceDrainProducer) : 0) |
                                   (typeless ? unsigned(TypelessViews) : 0) |
                                   (bgra ? unsigned(BgraViews) : 0) |
                                   (mixed ? unsigned(MixedViews) : 0) |
                                   (keyed_copy ? unsigned(KeyedCopyWrite) : 0) |
                                   (keyed_draw ? unsigned(KeyedDrawWrite) : 0) |
                                   (keyed_dispatch ? unsigned(KeyedDispatchWrite) : 0);
    if (!keyed && !fenced && !legacy && wcscmp(argv[1], L"control"))
        return 2;
    bool skipped = false;
    const bool pass = produce(keyed, drain_keyed, fenced, argv[2], argv[3], argv[4], fence_control, skipped);
    if (skipped)
        return 77;
    const char *result_name = keyed ? "KeyedMutexRoundTrip" : fenced ? "SharedFenceRoundTrip" : "SharedTextureControl";
    printf("%s: %s\n", result_name, pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
