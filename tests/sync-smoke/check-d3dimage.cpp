/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <memory>
#include <new>

using Microsoft::WRL::ComPtr;

struct On12Args {
    BOOL enable;
    IUnknown *device;
    IUnknown *queues[2];
    UINT count;
    UINT node;
};

constexpr UINT width = 160;
constexpr UINT height = 120;

struct Surface {
    ComPtr<IDirect3DDevice9Ex> device;
    ComPtr<IDirect3DTexture9> texture;
    ComPtr<IDirect3DSurface9> surface;
    ComPtr<IDirect3DQuery9> done;
    ComPtr<ID3D11DeviceContext> producer;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11Query> query;
};

static HRESULT create_device(HWND window, IDirect3DDevice9Ex **device)
{
    static const HMODULE module = LoadLibraryExW(L"d3d9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    using CreateOn12 = HRESULT (WINAPI *)(UINT, On12Args *, UINT, IDirect3D9Ex **);
    const auto create = reinterpret_cast<CreateOn12>(
        reinterpret_cast<void *>(GetProcAddress(module, "Direct3DCreate9On12Ex")));
    On12Args options = {};
    options.enable = TRUE;
    ComPtr<IDirect3D9Ex> api;
    HRESULT hr = create ? create(D3D_SDK_VERSION, &options, 1, &api) : E_NOINTERFACE;
    if (FAILED(hr))
        return hr;

    D3DPRESENT_PARAMETERS present = {};
    present.BackBufferWidth = present.BackBufferHeight = 1;
    present.BackBufferFormat = D3DFMT_UNKNOWN;
    present.Windowed = TRUE;
    present.SwapEffect = D3DSWAPEFFECT_DISCARD;
    present.hDeviceWindow = window;
    hr = api->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED | D3DCREATE_FPU_PRESERVE,
        &present, nullptr, device);
    if (FAILED(hr))
        return hr;

    const GUID on12_iid = {0xe7fda234, 0xb589, 0x4049, {0x94, 0x0d, 0x88, 0x78, 0x97, 0x75, 0x31, 0xc8}};
    ComPtr<IUnknown> interop;
    return (*device)->QueryInterface(on12_iid, &interop);
}

static HRESULT open_d3d11_surface(Surface &result)
{
    ComPtr<ID3D11Device> device;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, nullptr, &result.producer);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(hr = device->CreateTexture2D(&desc, nullptr, &texture))) return hr;
    if (FAILED(hr = device->CreateRenderTargetView(texture.Get(), nullptr, &result.target))) return hr;
    const D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
    if (FAILED(hr = device->CreateQuery(&query, &result.query))) return hr;
    ComPtr<IDXGIResource> resource;
    if (FAILED(hr = texture.As(&resource))) return hr;
    HANDLE legacy = nullptr;
    if (FAILED(hr = resource->GetSharedHandle(&legacy))) return hr;
    if (!legacy) return E_FAIL;
    hr = result.device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                      D3DPOOL_DEFAULT, &result.texture, &legacy);
    return FAILED(hr) ? hr : result.texture->GetSurfaceLevel(0, &result.surface);
}

extern "C" __declspec(dllexport) HRESULT
CreateD3DImageSurface(HWND window, UINT source, void **state, IDirect3DSurface9 **surface)
{
    *state = nullptr;
    *surface = nullptr;
    auto result = std::unique_ptr<Surface>(new (std::nothrow) Surface);
    if (!result)
        return E_OUTOFMEMORY;
    HRESULT hr = create_device(window, &result->device);
    if (FAILED(hr))
        return hr;

    if (source == 2) {
        hr = open_d3d11_surface(*result);
    } else if (source == 1) {
        HANDLE legacy = nullptr;
        hr = result->device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                          D3DPOOL_DEFAULT, &result->texture, &legacy);
        if (FAILED(hr) || !legacy)
            return FAILED(hr) ? hr : E_FAIL;
        hr = result->texture->GetSurfaceLevel(0, &result->surface);
    } else {
        hr = result->device->CreateRenderTarget(width, height, D3DFMT_A8R8G8B8,
                 D3DMULTISAMPLE_NONE, 0, FALSE, &result->surface, nullptr);
    }
    if (FAILED(hr))
        return hr;
    hr = result->device->CreateQuery(D3DQUERYTYPE_EVENT, &result->done);
    if (FAILED(hr))
        return hr;

    *surface = result->surface.Get();
    *state = result.release();
    return S_OK;
}

extern "C" __declspec(dllexport) HRESULT
DrawD3DImageSurface(void *state, D3DCOLOR color)
{
    auto &surface = *static_cast<Surface *>(state);
    if (surface.producer) {
        const FLOAT rgba[] = {((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f,
                              (color & 255) / 255.f, ((color >> 24) & 255) / 255.f};
        surface.producer->ClearRenderTargetView(surface.target.Get(), rgba);
        surface.producer->End(surface.query.Get());
        surface.producer->Flush();
        const ULONGLONG deadline = GetTickCount64() + 2000;
        HRESULT hr;
        while ((hr = surface.producer->GetData(surface.query.Get(), nullptr, 0,
                                               D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE &&
               GetTickCount64() < deadline)
            Sleep(1);
        return hr == S_FALSE ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : hr;
    }
    HRESULT hr = surface.device->ColorFill(surface.surface.Get(), nullptr, color);
    if (FAILED(hr))
        return hr;
    hr = surface.done->Issue(D3DISSUE_END);
    if (FAILED(hr))
        return hr;
    const ULONGLONG deadline = GetTickCount64() + 2000;
    while ((hr = surface.done->GetData(nullptr, 0, D3DGETDATA_FLUSH)) == S_FALSE &&
           GetTickCount64() < deadline)
        Sleep(1);
    return hr == S_FALSE ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : hr;
}

static bool check(const char *step, HRESULT hr)
{
    printf("WPF transfer %s=0x%08lx\n", step, static_cast<unsigned long>(hr));
    fflush(stdout);
    return SUCCEEDED(hr);
}

static bool read_surface(const char *step, IDirect3DDevice9Ex *device, IDirect3DSurface9 *surface,
                         D3DFORMAT format, D3DCOLOR expected)
{
    ComPtr<IDirect3DSurface9> staging;
    if (!check("create system-memory readback", device->CreateOffscreenPlainSurface(
            width, height, format, D3DPOOL_SYSTEMMEM, &staging, nullptr)) ||
        !check(step, device->GetRenderTargetData(surface, staging.Get())))
        return false;
    D3DLOCKED_RECT view = {};
    if (!check("lock system-memory readback", staging->LockRect(&view, nullptr, D3DLOCK_READONLY)))
        return false;
    const auto row = reinterpret_cast<const DWORD *>(static_cast<const char *>(view.pBits) +
                                                      (height / 2) * view.Pitch);
    const auto actual = row[width / 2];
    staging->UnlockRect();
    printf("WPF transfer %s pixel=%08lx expected=%08lx\n", step,
           static_cast<unsigned long>(actual), static_cast<unsigned long>(expected));
    const DWORD mask = format == D3DFMT_X8R8G8B8 ? 0xffffff : 0xffffffff;
    return (actual & mask) == (expected & mask);
}

static bool sample_front(IDirect3DDevice9Ex *device, IDirect3DTexture9 *texture, D3DCOLOR expected)
{
    struct Vertex {
        float x, y, z, w, u, v;
    };
    const Vertex quad[] = {
        {-0.5f, -0.5f, 0, 1, 0, 0},
        {width - 0.5f, -0.5f, 0, 1, 1, 0},
        {-0.5f, height - 0.5f, 0, 1, 0, 1},
        {width - 0.5f, height - 0.5f, 0, 1, 1, 1},
    };
    ComPtr<IDirect3DSurface9> target;
    if (!check("create sampling render target", device->CreateRenderTarget(width, height, D3DFMT_A8R8G8B8,
            D3DMULTISAMPLE_NONE, 0, FALSE, &target, nullptr)) ||
        !check("bind sampling render target", device->SetRenderTarget(0, target.Get())) ||
        !check("clear sampling render target", device->ColorFill(target.Get(), nullptr, 0xff147b33)) ||
        !check("bind sampling texture", device->SetTexture(0, texture)) ||
        !check("configure sampling positions", device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1)) ||
        !check("disable culling", device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE)) ||
        !check("disable depth", device->SetRenderState(D3DRS_ZENABLE, FALSE)) ||
        !check("disable lighting", device->SetRenderState(D3DRS_LIGHTING, FALSE)) ||
        !check("enable texture alpha", device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1)) ||
        !check("choose texture alpha", device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE)) ||
        !check("enable texture color", device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1)) ||
        !check("choose texture color", device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE)) ||
        !check("begin sampling draw", device->BeginScene()))
        return false;

    const HRESULT draw = device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
    const HRESULT end = device->EndScene();
    return check("sample shared front buffer", draw) && check("end sampling draw", end) &&
           read_surface("sampled render target", device, target.Get(), D3DFMT_A8R8G8B8, expected);
}

extern "C" __declspec(dllexport) BOOL
CheckD3DImageTransfer(HWND window, void *state, BOOL opaque)
{
    const auto &source = *static_cast<Surface *>(state);
    constexpr D3DCOLOR color = D3DCOLOR_ARGB(255, 220, 48, 30);
    const D3DFORMAT format = opaque ? D3DFMT_X8R8G8B8 : D3DFMT_A8R8G8B8;
    printf("WPF transfer front format=%s\n", opaque ? "BGRX" : "BGRA");
    if (!check("draw source", DrawD3DImageSurface(state, color)) ||
        !read_surface("producer readback", source.device.Get(), source.surface.Get(), D3DFMT_A8R8G8B8, color))
        return FALSE;

    ComPtr<IDirect3DDevice9Ex> reader;
    ComPtr<IDirect3DTexture9> owned, imported;
    ComPtr<IDirect3DSurface9> front, alias, flush;
    HANDLE legacy = nullptr;
    if (!check("create front-buffer device", create_device(window, &reader)) ||
        !check("create legacy front-buffer texture", reader->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET,
            format, D3DPOOL_DEFAULT, &owned, &legacy)) || !legacy ||
        !check("open front-buffer texture on source device", source.device->CreateTexture(
            width, height, 1, D3DUSAGE_RENDERTARGET, format, D3DPOOL_DEFAULT, &imported, &legacy)) ||
        !check("get front buffer", owned->GetSurfaceLevel(0, &front)) ||
        !check("get front-buffer alias", imported->GetSurfaceLevel(0, &alias)))
        return FALSE;

    const RECT dirty = {0, 0, width, height};
    if (!check("copy source into front-buffer alias", source.device->StretchRect(
            source.surface.Get(), &dirty, alias.Get(), &dirty, D3DTEXF_NONE)))
        return FALSE;

    const RECT corner = {0, 0, 16, 16};
    const RECT first_pixel = {0, 0, 1, 1};
    D3DLOCKED_RECT sample = {};
    const bool lock_ok = check("create lockable flush target", source.device->CreateRenderTarget(
        16, 16, format, D3DMULTISAMPLE_NONE, 0, TRUE, &flush, nullptr)) &&
        check("copy into flush target", source.device->StretchRect(alias.Get(), &corner, flush.Get(), &corner,
                                                                   D3DTEXF_NONE)) &&
        check("lock flush target", flush->LockRect(&sample, &first_pixel, D3DLOCK_READONLY));
    bool flush_pixel_ok = false;
    if (lock_ok) {
        const DWORD actual = *static_cast<const DWORD *>(sample.pBits);
        const DWORD mask = opaque ? 0xffffff : 0xffffffff;
        flush_pixel_ok = (actual & mask) == (color & mask);
        printf("WPF transfer lock pixel=%08lx\n", static_cast<unsigned long>(actual));
        check("unlock flush target", flush->UnlockRect());
    }
    const bool front_after_lock = lock_ok &&
        read_surface("owner readback after lock", reader.Get(), front.Get(), format, color);

    if (!check("issue completion query", source.done->Issue(D3DISSUE_END)))
        return FALSE;
    const ULONGLONG deadline = GetTickCount64() + 2000;
    HRESULT hr;
    while ((hr = source.done->GetData(nullptr, 0, D3DGETDATA_FLUSH)) == S_FALSE &&
           GetTickCount64() < deadline)
        Sleep(1);
    const bool alias_ok = hr == S_OK &&
        read_surface("alias readback after completion query", source.device.Get(), alias.Get(), format, color);
    const bool front_ok = hr == S_OK &&
        read_surface("owner readback after completion query", reader.Get(), front.Get(), format, color);
    const bool sample_ok = front_ok && sample_front(reader.Get(), owned.Get(), color);
    printf("WPF transfer results lock=%d lockPixel=%d ownerAfterLock=%d aliasAfterQuery=%d ownerAfterQuery=%d sampled=%d query=0x%08lx\n",
           lock_ok, flush_pixel_ok, front_after_lock, alias_ok, front_ok, sample_ok, static_cast<unsigned long>(hr));
    fflush(stdout);
    return lock_ok && flush_pixel_ok && front_after_lock && alias_ok && front_ok && sample_ok;
}

extern "C" __declspec(dllexport) void
DestroyD3DImageSurface(void *state)
{
    delete static_cast<Surface *>(state);
}
