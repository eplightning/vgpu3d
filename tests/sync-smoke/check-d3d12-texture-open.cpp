/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <d3d11_4.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cwchar>
#include <string>
#include <utility>

using Microsoft::WRL::ComPtr;
constexpr UINT dimension = 37;
constexpr DWORD timeout_ms = 5000;
static DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
static const SECURITY_ATTRIBUTES inherit = {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};

static bool success(const char *step, HRESULT status)
{
    printf("%s 0x%08lx\n", step, static_cast<unsigned long>(status));
    return SUCCEEDED(status);
}

struct Queue {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;

    bool init()
    {
        const D3D12_COMMAND_QUEUE_DESC desc = {};
        return success("Create D3D12 device", D3D12CreateDevice(
                    nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) &&
               success("Create D3D12 queue", device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) &&
               success("Create D3D12 allocator", device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               success("Create D3D12 list", device->CreateCommandList(
                    0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
    }

    bool finish(ID3D12Fence *shared = nullptr)
    {
        ComPtr<ID3D12Fence> fence;
        Handle event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
        if (!event.value || !success("Close D3D12 list", list->Close()) ||
            (!shared && !success("Create D3D12 fence", device->CreateFence(
                0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))))
            return false;
        ID3D12CommandList *commands[] = {list.Get()};
        queue->ExecuteCommandLists(1, commands);
        if (shared)
            return success("Signal D3D12 shared texture fence", queue->Signal(shared, 1));
        if (!success("Signal D3D12 fence", queue->Signal(fence.Get(), 1)) ||
            !success("Arm D3D12 fence", fence->SetEventOnCompletion(1, event.value)))
            return false;
        const DWORD status = WaitForSingleObject(event.value, timeout_ms);
        const UINT64 value = fence->GetCompletedValue();
        if (status == WAIT_OBJECT_0 && value >= 1 && value != UINT64_MAX)
            return true;
        printf("FAIL D3D12 drain wait=%lu value=%llu\n", status, static_cast<unsigned long long>(value));
        return false;
    }
};

static uint32_t expected(UINT x, UINT y)
{
    return 0xff000000u | ((x * 7u) & 255) | (((y * 11u) & 255) << 8) | (0x91u << 16);
}

static bool pixels(ID3D12Resource *buffer, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &layout, bool upload)
{
    const SIZE_T begin = SIZE_T(layout.Offset);
    const SIZE_T end = begin + SIZE_T(layout.Footprint.RowPitch) * (dimension - 1) +
                       dimension * sizeof(uint32_t);
    if (end > buffer->GetDesc().Width) {
        puts("FAIL transfer footprint exceeds the buffer");
        return false;
    }
    const D3D12_RANGE read = {upload ? 0 : begin, upload ? 0 : end};
    void *data = nullptr;
    if (!success("Map D3D12 transfer buffer", buffer->Map(0, &read, &data)))
        return false;
    bool ok = true;
    for (UINT y = 0; y < dimension && ok; ++y) {
        auto *row = reinterpret_cast<uint32_t *>(static_cast<char *>(data) + layout.Offset +
                                                 size_t(y) * layout.Footprint.RowPitch);
        for (UINT x = 0; x < dimension; ++x) {
            if (upload) {
                row[x] = expected(x, y);
            } else if (row[x] != expected(x, y)) {
                printf("FAIL pixel (%u,%u) actual=%08x expected=%08x\n", x, y, row[x], expected(x, y));
                ok = false;
                break;
            }
        }
    }
    const D3D12_RANGE written = {upload ? begin : 0, upload ? end : 0};
    buffer->Unmap(0, &written);
    return ok;
}

static bool transfer(Queue &gpu, ID3D12Resource *texture, bool upload,
                     ComPtr<ID3D12Resource> &buffer, ID3D12Fence *signal = nullptr)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != dimension ||
        desc.Height != dimension || desc.Format != format)
        return false;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
    UINT64 bytes = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &bytes);

    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC descBuffer = {};
    descBuffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    descBuffer.Width = bytes;
    descBuffer.Height = 1;
    descBuffer.MipLevels = 1;
    descBuffer.DepthOrArraySize = 1;
    descBuffer.SampleDesc.Count = 1;
    descBuffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (!success("Create D3D12 transfer buffer", gpu.device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &descBuffer,
            upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&buffer))))
        return false;
    D3D12_TEXTURE_COPY_LOCATION packed = {};
    packed.pResource = buffer.Get();
    packed.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    packed.PlacedFootprint = layout;
    D3D12_TEXTURE_COPY_LOCATION image = {};
    image.pResource = texture;
    if (upload && !pixels(buffer.Get(), layout, true))
        return false;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = upload ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
    gpu.list->ResourceBarrier(1, &barrier);
    gpu.list->CopyTextureRegion(upload ? &image : &packed, 0, 0, 0, upload ? &packed : &image, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &barrier);
    return gpu.finish(signal) && (upload || pixels(buffer.Get(), layout, false));
}

static bool read12(HANDLE shared, HANDLE fence)
{
    Queue consumer;
    ComPtr<ID3D12Resource> opened, readback;
    if (!consumer.init() || !success("Open NT texture in D3D12", consumer.device->OpenSharedHandle(
            shared, IID_PPV_ARGS(&opened))))
        return false;
    ComPtr<ID3D12Fence> wait;
    if (fence && (!success("Open shared fence in D3D12", consumer.device->OpenSharedHandle(
            fence, IID_PPV_ARGS(&wait))) ||
        !success("Queue D3D12 GPU wait", consumer.queue->Wait(wait.Get(), 1))))
        return false;
    return transfer(consumer, opened.Get(), false, readback);
}

static bool create11(bool on12, ComPtr<ID3D11Device> &device,
                     ComPtr<ID3D11DeviceContext> &context)
{
    if (!on12)
        return success("Create D3D11 device", D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                       0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
    ComPtr<ID3D12Device> backing;
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC desc = {};
    const auto create = reinterpret_cast<PFN_D3D11ON12_CREATE_DEVICE>(
        reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "D3D11On12CreateDevice")));
    if (!create || !success("Create D3D11On12 backing device", D3D12CreateDevice(
            nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&backing))) ||
        !success("Create D3D11On12 backing queue", backing->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))))
        return false;
    IUnknown *queues[] = {queue.Get()};
    return success("Create D3D11On12 device", create(backing.Get(), 0, nullptr, 0, queues, 1, 0,
                                                     &device, &context, nullptr));
}

static bool read11(HANDLE shared, HANDLE fence, bool keyed, bool on12)
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> opened, staging;
    if (!create11(on12, device, context) ||
        !success("Find ID3D11Device1", device.As(&device1)) ||
        !success("Open NT texture in D3D11", device1->OpenSharedResource1(shared, IID_PPV_ARGS(&opened))))
        return false;

    ComPtr<ID3D11Fence> wait;
    ComPtr<IDXGIKeyedMutex> mutex;
    if (fence) {
        ComPtr<ID3D11Device5> device5;
        ComPtr<ID3D11DeviceContext4> context4;
        if (!success("Find ID3D11Device5", device.As(&device5)) ||
            !success("Open shared fence in D3D11", device5->OpenSharedFence(fence, IID_PPV_ARGS(&wait))) ||
            !success("Find ID3D11DeviceContext4", context.As(&context4)) ||
            !success("Queue D3D11 GPU wait", context4->Wait(wait.Get(), 1)))
            return false;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    opened->GetDesc(&desc);
    if (desc.Width != dimension || desc.Height != dimension || desc.Format != format ||
        desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1) {
        puts("FAIL D3D11 imported texture descriptor");
        return false;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!success("Create D3D11 staging texture", device->CreateTexture2D(&desc, nullptr, &staging)))
        return false;

    if (keyed && (!success("Find consumer keyed mutex", opened.As(&mutex)) ||
        mutex->AcquireSync(1, timeout_ms) != S_OK)) {
        puts("FAIL acquire consumer key 1");
        return false;
    }
    context->CopyResource(staging.Get(), opened.Get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (!success("Map D3D11 staging texture", context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        if (mutex)
            mutex->ReleaseSync(2);
        return false;
    }
    bool ok = true;
    for (UINT y = 0; y < dimension && ok; ++y) {
        const auto *row = reinterpret_cast<const uint32_t *>(
            static_cast<const char *>(mapped.pData) + size_t(y) * mapped.RowPitch);
        for (UINT x = 0; x < dimension; ++x) {
            if (row[x] != expected(x, y)) {
                printf("FAIL pixel (%u,%u) actual=%08x expected=%08x\n", x, y, row[x], expected(x, y));
                ok = false;
                break;
            }
        }
    }
    context->Unmap(staging.Get(), 0);
    return (!mutex || success("Release consumer key 2", mutex->ReleaseSync(2))) && ok;
}

static bool consume(const wchar_t *api, HANDLE texture, HANDLE fence, bool keyed)
{
    return !wcscmp(api, L"12") ? read12(texture, fence) :
           read11(texture, fence, keyed, !wcscmp(api, L"11on12"));
}

static bool handoff(const wchar_t *api, const wchar_t *peer, HANDLE texture, HANDLE fence, bool keyed)
{
    if (!peer)
        return consume(api, texture, fence, keyed);
    auto command = L"\"" + std::wstring(peer) + L"\" --read " + api + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(texture)) + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(fence)) + L" " +
        std::to_wstring(static_cast<unsigned>(format)) + L" " + (keyed ? L"1" : L"0");
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info = {};
    if (!CreateProcessW(peer, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info))
        return success("Start texture consumer", HRESULT_FROM_WIN32(GetLastError()));
    Handle child{info.hProcess}, thread{info.hThread};
    DWORD code = 1;
    if (WaitForSingleObject(child.value, 12000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.value, &code) || code != 0) {
        printf("FAIL child texture consumer exit=%lu\n", code);
        return false;
    }
    return true;
}

static bool from11(const wchar_t *api, const wchar_t *peer, bool fenced, bool keyed)
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIResource1> resource;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = desc.Height = dimension;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                     (keyed ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED);
    Handle shared, fence;
    if (!create11(false, device, context) ||
        !success("Create D3D11 shared texture", device->CreateTexture2D(&desc, nullptr, &texture)) ||
        !success("Find IDXGIResource1", texture.As(&resource)) ||
        !success("Export D3D11 NT handle", resource->CreateSharedHandle(&inherit,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared.value)))
        return false;
    ComPtr<IDXGIKeyedMutex> mutex;
    if (keyed && (!success("Find producer keyed mutex", texture.As(&mutex)) ||
        mutex->AcquireSync(0, timeout_ms) != S_OK)) {
        puts("FAIL acquire producer key 0");
        return false;
    }

    uint32_t pattern[dimension][dimension];
    for (UINT y = 0; y < dimension; ++y)
        for (UINT x = 0; x < dimension; ++x)
            pattern[y][x] = expected(x, y);
    context->UpdateSubresource(texture.Get(), 0, nullptr, pattern, sizeof(pattern[0]), sizeof(pattern));
    ComPtr<ID3D11Fence> signal;
    if (fenced) {
        ComPtr<ID3D11Device5> device5;
        ComPtr<ID3D11DeviceContext4> context4;
        if (!success("Find ID3D11Device5", device.As(&device5)) ||
            !success("Create D3D11 handoff fence", device5->CreateFence(
                0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&signal))) ||
            !success("Export D3D11 handoff fence", signal->CreateSharedHandle(&inherit, GENERIC_ALL, nullptr,
                                                                             &fence.value)) ||
            !success("Find ID3D11DeviceContext4", context.As(&context4)) ||
            !success("Signal D3D11 shared texture fence", context4->Signal(signal.Get(), 1)))
            return false;
        context->Flush();
    } else if (keyed) {
        if (!success("Release producer key 1", mutex->ReleaseSync(1)))
            return false;
    } else {
        ComPtr<ID3D11Query> done;
        const D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
        if (!success("Create D3D11 completion query", device->CreateQuery(&query, &done)))
            return false;
        context->End(done.Get());
        context->Flush();
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        HRESULT hr;
        while ((hr = context->GetData(done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE &&
               GetTickCount64() < deadline)
            Sleep(1);
        if (hr != S_OK) {
            printf("FAIL D3D11 completion query 0x%08lx\n", static_cast<unsigned long>(hr));
            return false;
        }
    }
    return handoff(api, peer, shared.value, fence.value, keyed);
}

static bool make12(Queue &producer, bool share, UINT16 mips, ComPtr<ID3D12Resource> &texture)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = dimension;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = mips;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (mips == 1)
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    return success("Create D3D12 texture", producer.device->CreateCommittedResource(
        &heap, share ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)));
}

static bool from12(const wchar_t *api, const wchar_t *peer, bool fenced)
{
    Queue producer;
    ComPtr<ID3D12Resource> texture;
    Handle shared;
    if (!producer.init() || !make12(producer, true, 1, texture) ||
        !success("Export D3D12 NT handle", producer.device->CreateSharedHandle(
            texture.Get(), &inherit, GENERIC_ALL, nullptr, &shared.value)))
        return false;

    ComPtr<ID3D12Fence> signal;
    Handle fence;
    if (fenced && (!success("Create D3D12 handoff fence", producer.device->CreateFence(
            0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&signal))) ||
        !success("Export D3D12 handoff fence", producer.device->CreateSharedHandle(
            signal.Get(), &inherit, GENERIC_ALL, nullptr, &fence.value))))
        return false;
    ComPtr<ID3D12Resource> upload;
    return transfer(producer, texture.Get(), true, upload, signal.Get()) &&
           handoff(api, peer, shared.value, fence.value, false);
}

static std::wstring lifetime_name(DWORD pid, const wchar_t *suffix)
{
    return L"Local\\vgpu-texture-" + std::to_wstring(pid) + suffix;
}

static bool lifetime_producer(DWORD parent)
{
    Handle ready{OpenEventW(EVENT_MODIFY_STATE, FALSE, lifetime_name(parent, L"-ready").c_str())};
    Handle opened{OpenEventW(SYNCHRONIZE, FALSE, lifetime_name(parent, L"-opened").c_str())};
    Queue producer;
    ComPtr<ID3D12Resource> texture, upload;
    Handle shared;
    return ready.value && opened.value && producer.init() && make12(producer, true, 1, texture) &&
           success("Export named D3D12 texture", producer.device->CreateSharedHandle(
               texture.Get(), nullptr, GENERIC_ALL, lifetime_name(parent, L"-nt").c_str(), &shared.value)) &&
           transfer(producer, texture.Get(), true, upload) &&
           SetEvent(ready.value) && WaitForSingleObject(opened.value, timeout_ms) == WAIT_OBJECT_0;
}

static bool lifetime_consumer(const wchar_t *peer)
{
    const DWORD pid = GetCurrentProcessId();
    Handle ready{CreateEventW(nullptr, FALSE, FALSE, lifetime_name(pid, L"-ready").c_str())};
    Handle opened{CreateEventW(nullptr, FALSE, FALSE, lifetime_name(pid, L"-opened").c_str())};
    if (!ready.value || !opened.value)
        return false;
    auto command = L"\"" + std::wstring(peer) + L"\" --lifetime-producer " + std::to_wstring(pid);
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info = {};
    if (!CreateProcessW(peer, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info))
        return success("Start lifetime producer", HRESULT_FROM_WIN32(GetLastError()));
    Handle process{info.hProcess}, thread{info.hThread};
    const HANDLE waiting[] = {ready.value, process.value};
    if (WaitForMultipleObjects(ARRAYSIZE(waiting), waiting, FALSE, timeout_ms * 2) != WAIT_OBJECT_0) {
        puts("FAIL producer did not publish the shared texture");
        return false;
    }

    Queue consumer;
    Handle shared;
    ComPtr<ID3D12Resource> texture, readback;
    if (!consumer.init() || !success("Find named D3D12 texture", consumer.device->OpenSharedHandleByName(
            lifetime_name(pid, L"-nt").c_str(), GENERIC_ALL, &shared.value)) ||
        !success("Open D3D12 texture before producer exits", consumer.device->OpenSharedHandle(
            shared.value, IID_PPV_ARGS(&texture))))
        return false;
    CloseHandle(shared.value);
    shared.value = nullptr;

    DWORD code = 1;
    if (!SetEvent(opened.value) || WaitForSingleObject(process.value, timeout_ms) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(process.value, &code) || code != 0) {
        printf("FAIL producer exit=%lu\n", code);
        return false;
    }
    puts("Producer exited while consumer held only the opened texture");
    if (!transfer(consumer, texture.Get(), false, readback))
        return false;
    puts("PASS shared texture pixels survived the producer exit");
    return true;
}

static bool trace_shape(const wchar_t *mode)
{
    if (!wcscmp(mode, L"on12")) {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<IDXGIResource1> dxgi;
        Handle shared;
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = desc.Height = dimension;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        return create11(true, device, context) &&
               success("Create keyed D3D11On12 texture", device->CreateTexture2D(&desc, nullptr, &texture)) &&
               success("Get keyed D3D11On12 DXGI resource", texture.As(&dxgi)) &&
               success("Export keyed D3D11On12 texture", dxgi->CreateSharedHandle(nullptr,
                   DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared.value));
    }

    Queue producer;
    ComPtr<ID3D12Resource> texture;
    const bool share = wcscmp(mode, L"private") != 0;
    const bool mipped = !wcscmp(mode, L"mipped");
    if (!producer.init() || !make12(producer, share, mipped ? 2 : 1, texture))
        return false;
    Handle shared;
    if (share && !success("Export shaped D3D12 texture", producer.device->CreateSharedHandle(
            texture.Get(), nullptr, GENERIC_ALL, nullptr, &shared.value))) {
        if (mipped)
            puts("Unsupported mipped texture was rejected at export");
        return mipped && !shared.value;
    }
    if (!mipped)
        return true;

    Queue consumer;
    ComPtr<ID3D12Resource> unsupported;
    if (!consumer.init())
        return false;
    const HRESULT hr = consumer.device->OpenSharedHandle(shared.value, IID_PPV_ARGS(&unsupported));
    printf("Unsupported mipped shared open=0x%08lx\n", static_cast<unsigned long>(hr));
    return FAILED(hr) && !unsupported;
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && !wcscmp(argv[1], L"--lifetime"))
        return lifetime_consumer(argv[2]) ? 0 : 1;
    if (argc == 3 && !wcscmp(argv[1], L"--lifetime-producer"))
        return lifetime_producer(wcstoul(argv[2], nullptr, 10)) ? 0 : 1;
    if (argc == 3 && !wcscmp(argv[1], L"--trace-shape")) {
        const bool passed = trace_shape(argv[2]);
        if (passed)
            puts("PASS create control");
        return passed ? 0 : 1;
    }
    if (argc == 7 && !wcscmp(argv[1], L"--read")) {
        Handle texture{reinterpret_cast<HANDLE>(static_cast<uintptr_t>(wcstoull(argv[3], nullptr, 10)))};
        Handle fence{reinterpret_cast<HANDLE>(static_cast<uintptr_t>(wcstoull(argv[4], nullptr, 10)))};
        format = static_cast<DXGI_FORMAT>(wcstoul(argv[5], nullptr, 10));
        return consume(argv[2], texture.value, fence.value, !wcscmp(argv[6], L"1")) ? 0 : 1;
    }

    if (argc < 5 || argc > 6)
        return 2;
    const bool producer12 = !wcscmp(argv[1], L"12");
    const bool fenced = !wcscmp(argv[3], L"fence"), keyed = !wcscmp(argv[3], L"keyed");
    format = static_cast<DXGI_FORMAT>(wcstoul(argv[4], nullptr, 10));
    const wchar_t *peer = argc == 6 ? argv[5] : nullptr;
    const bool passed = producer12 ? from12(argv[2], peer, fenced) :
                                     from11(argv[2], peer, fenced, keyed);
    if (passed)
        puts("PASS shared NT texture aliased and pixels matched");
    return passed ? 0 : 1;
}
