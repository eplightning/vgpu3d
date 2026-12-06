// SPDX-License-Identifier: MIT
#define COBJMACROS
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 32 };

static HRESULT
export_texture(ID3D11Texture2D *texture, BOOL nt, HANDLE *handle)
{
    IDXGIResource1 *resource = NULL;
    HRESULT hr = ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource1, (void **)&resource);
    if (SUCCEEDED(hr)) {
        hr = nt ? IDXGIResource1_CreateSharedHandle(resource, NULL,
                      DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, handle)
                : IDXGIResource1_GetSharedHandle(resource, handle);
        IDXGIResource1_Release(resource);
    }
    return hr;
}

static HRESULT
open_texture(ID3D11Device1 *device, HANDLE handle, BOOL nt, ID3D11Texture2D **texture)
{
    return nt ? ID3D11Device1_OpenSharedResource1(device, handle, &IID_ID3D11Texture2D, (void **)texture)
              : ID3D11Device1_OpenSharedResource(device, handle, &IID_ID3D11Texture2D, (void **)texture);
}

static HRESULT
flush_texture(ID3D11Device1 *device, ID3D11DeviceContext *context)
{
    D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
    ID3D11Query *event = NULL;
    HRESULT hr = ID3D11Device1_CreateQuery(device, &desc, &event);
    if (FAILED(hr))
        return hr;

    ID3D11DeviceContext_End(context, (ID3D11Asynchronous *)event);
    ID3D11DeviceContext_Flush(context);
    const ULONGLONG deadline = GetTickCount64() + 3000;
    do {
        hr = ID3D11DeviceContext_GetData(context, (ID3D11Asynchronous *)event, NULL, 0,
                                         D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr != S_FALSE)
            break;
        Sleep(1);
    } while (GetTickCount64() < deadline);
    ID3D11Query_Release(event);
    return hr == S_FALSE ? HRESULT_FROM_WIN32(WAIT_TIMEOUT) : hr;
}

static HRESULT
check_pixels(ID3D11Device1 *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture,
             const char *stage, unsigned char expected)
{
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(texture, &desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D *readback = NULL;
    HRESULT hr = ID3D11Device1_CreateTexture2D(device, &desc, NULL, &readback);
    if (SUCCEEDED(hr)) {
        ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)readback, (ID3D11Resource *)texture);
        D3D11_MAPPED_SUBRESOURCE mapped;
        hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(hr)) {
            const unsigned char *pixels = mapped.pData;
            const unsigned char first = pixels[0];
            const unsigned char last = pixels[(WIDTH - 1) * mapped.RowPitch + WIDTH - 1];
            if (first != expected || last != expected)
                hr = E_FAIL;
            printf("%s expected=%02x first=%02x last=%02x\n", stage, expected, first, last);
            ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)readback, 0);
        }
        ID3D11Texture2D_Release(readback);
    }
    if (FAILED(hr))
        printf("FAIL %s (0x%08lx)\n", stage, (unsigned long)hr);
    return hr;
}

static int
check_alpha(ID3D11Device1 *producer, ID3D11DeviceContext *producer_context,
            ID3D11Device1 *consumer, ID3D11DeviceContext *consumer_context, BOOL nt)
{
    printf("A8 %s\n", nt ? "NT" : "legacy");
    unsigned char pixels[WIDTH * WIDTH];
    memset(pixels, 0x7d, sizeof(pixels));
    const D3D11_SUBRESOURCE_DATA initial = {pixels, WIDTH, 0};
    D3D11_TEXTURE2D_DESC desc = {
        .Width = WIDTH, .Height = WIDTH, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_A8_UNORM, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
        .MiscFlags = D3D11_RESOURCE_MISC_SHARED | (nt ? D3D11_RESOURCE_MISC_SHARED_NTHANDLE : 0),
    };

    ID3D11Texture2D *shared = NULL, *opened = NULL, *private = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    HANDLE handle = NULL;
    int errors = 0;
    const char *stage = "create shared texture";
    HRESULT hr = ID3D11Device1_CreateTexture2D(producer, &desc, &initial, &shared);
    if (FAILED(hr)) goto done;

    stage = "flush initial upload";
    hr = flush_texture(producer, producer_context);
    if (FAILED(hr)) goto done;
    stage = "export handle";
    hr = export_texture(shared, nt, &handle);
    if (FAILED(hr)) goto done;
    stage = "open handle";
    hr = open_texture(consumer, handle, nt, &opened);
    if (FAILED(hr)) goto done;

    errors += FAILED(check_pixels(consumer, consumer_context, opened, "imported initial pixels", 0x7d));

    desc.MiscFlags = 0;
    stage = "create private texture";
    hr = ID3D11Device1_CreateTexture2D(producer, &desc, &initial, &private);
    if (FAILED(hr)) goto done;
    stage = "create private RTV";
    hr = ID3D11Device1_CreateRenderTargetView(producer, (ID3D11Resource *)private, NULL, &rtv);
    if (FAILED(hr)) goto done;
    const FLOAT clear[] = {0.25f, 0.5f, 0.75f, 0xa3 / 255.0f};
    ID3D11DeviceContext_ClearRenderTargetView(producer_context, rtv, clear);
    errors += FAILED(check_pixels(producer, producer_context, private, "private clear before sharing", 0xa3));

    ID3D11DeviceContext_CopyResource(producer_context, (ID3D11Resource *)shared, (ID3D11Resource *)private);
    stage = "flush private to shared copy";
    hr = flush_texture(producer, producer_context);
    if (FAILED(hr)) goto done;
    errors += FAILED(check_pixels(producer, producer_context, shared, "producer shared pixels after copy", 0xa3));
    errors += FAILED(check_pixels(consumer, consumer_context, opened, "imported pixels after copy", 0xa3));

done:
    if (FAILED(hr)) {
        printf("FAIL %s (0x%08lx)\n", stage, (unsigned long)hr);
        ++errors;
    }
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (private) ID3D11Texture2D_Release(private);
    if (opened) ID3D11Texture2D_Release(opened);
    if (nt && handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    if (shared) ID3D11Texture2D_Release(shared);
    return errors;
}

static int
compare_ticks(const void *left, const void *right)
{
    const LONGLONG a = *(const LONGLONG *)left, b = *(const LONGLONG *)right;
    return (a > b) - (a < b);
}

static int
time_shared_opens(ID3D11Device1 *producer, ID3D11DeviceContext *producer_context,
                  ID3D11Device1 *consumer, BOOL nt)
{
    enum { WARMUP = 8, SAMPLES = 64, COUNT = WARMUP + SAMPLES };
    const D3D11_TEXTURE2D_DESC desc = {
        .Width = 256, .Height = 256, .MipLevels = 1, .ArraySize = 1, .SampleDesc = {1, 0},
        .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
        .MiscFlags = D3D11_RESOURCE_MISC_SHARED | (nt ? D3D11_RESOURCE_MISC_SHARED_NTHANDLE : 0),
    };
    ID3D11Texture2D *shared[COUNT] = {NULL}, *opened[COUNT] = {NULL};
    HANDLE handles[COUNT] = {NULL};
    LONGLONG samples[SAMPLES];
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);

    HRESULT hr = S_OK;
    for (unsigned i = 0; i < COUNT; ++i) {
        hr = ID3D11Device1_CreateTexture2D(producer, &desc, NULL, &shared[i]);
        if (FAILED(hr)) goto done;
        hr = export_texture(shared[i], nt, &handles[i]);
        if (FAILED(hr)) goto done;
    }
    hr = flush_texture(producer, producer_context);
    if (FAILED(hr)) goto done;

    for (unsigned i = 0; i < COUNT; ++i) {
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        hr = open_texture(consumer, handles[i], nt, &opened[i]);
        QueryPerformanceCounter(&end);
        if (FAILED(hr)) goto done;
        if (i >= WARMUP)
            samples[i - WARMUP] = end.QuadPart - start.QuadPart;
    }
    qsort(samples, SAMPLES, sizeof(samples[0]), compare_ticks);
    const double us_per_tick = 1e6 / frequency.QuadPart;
    printf("Import timing: BGRA %s n=%u median_us=%.1f p95_us=%.1f max_us=%.1f\n",
           nt ? "NT" : "legacy", SAMPLES,
           (samples[SAMPLES / 2 - 1] + samples[SAMPLES / 2]) * 0.5 * us_per_tick,
           samples[(95 * SAMPLES + 99) / 100 - 1] * us_per_tick, samples[SAMPLES - 1] * us_per_tick);

done:
    for (unsigned i = 0; i < COUNT; ++i) {
        if (opened[i]) ID3D11Texture2D_Release(opened[i]);
        if (nt && handles[i] && handles[i] != INVALID_HANDLE_VALUE) CloseHandle(handles[i]);
        if (shared[i]) ID3D11Texture2D_Release(shared[i]);
    }
    if (FAILED(hr))
        printf("FAIL BGRA %s import timing (0x%08lx)\n", nt ? "NT" : "legacy", (unsigned long)hr);
    return FAILED(hr);
}

int wmain(int argc, wchar_t **argv)
{
    if (argc != 2) {
        puts("Expected an absolute path to the selected Venus DLL.");
        return 2;
    }
    ID3D11Device *devices[2] = {NULL};
    ID3D11Device1 *extended[2] = {NULL};
    ID3D11DeviceContext *contexts[2] = {NULL};
    int status = 2;
    for (unsigned i = 0; i < 2; ++i) {
        HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                      NULL, 0, D3D11_SDK_VERSION, &devices[i], NULL, &contexts[i]);
        if (SUCCEEDED(hr))
            hr = ID3D11Device_QueryInterface(devices[i], &IID_ID3D11Device1, (void **)&extended[i]);
        if (FAILED(hr)) {
            printf("FAIL D3D11 device %u (0x%08lx)\n", i, (unsigned long)hr);
            goto done;
        }
    }

    if (!GetModuleHandleW(argv[1])) {
        printf("FAIL requested Venus DLL was not loaded: %ls\n", argv[1]);
        goto done;
    }
    printf("Loaded Venus: %ls\n", argv[1]);
    const int legacy = check_alpha(extended[0], contexts[0], extended[1], contexts[1], FALSE);
    const int nt = check_alpha(extended[0], contexts[0], extended[1], contexts[1], TRUE);
    const int legacy_timing = time_shared_opens(extended[0], contexts[0], extended[1], FALSE);
    const int nt_timing = time_shared_opens(extended[0], contexts[0], extended[1], TRUE);
    status = legacy || nt || legacy_timing || nt_timing ? 1 : 0;

done:
    for (unsigned i = 0; i < 2; ++i) {
        if (contexts[i]) ID3D11DeviceContext_Release(contexts[i]);
        if (extended[i]) ID3D11Device1_Release(extended[i]);
        if (devices[i]) ID3D11Device_Release(devices[i]);
    }
    return status;
}
