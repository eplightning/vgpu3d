/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
constexpr DWORD timeout_ms = 5000;
constexpr uint32_t pattern = 0x7192dab3;
constexpr UINT bytes = 4096;

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};

static void require(bool success, const char *stage)
{
    if (!success)
        throw std::runtime_error(stage);
}

static void check(HRESULT hr, const char *stage)
{
    if (FAILED(hr)) {
        printf("%s: 0x%08lx\n", stage, static_cast<unsigned long>(hr));
        throw std::runtime_error(stage);
    }
}

static ComPtr<IDXGIAdapter1> virtio_adapter()
{
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT index = 0; factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf()) == S_OK; ++index) {
        DXGI_ADAPTER_DESC1 desc{};
        check(adapter->GetDesc1(&desc), "Read adapter description");
        if (wcsstr(desc.Description, L"VirtIO GPU")) {
            printf("Adapter: %ls\n", desc.Description);
            return adapter;
        }
    }
    throw std::runtime_error("VirtIO GPU adapter is missing");
}

static ComPtr<ID3D12Device> create12(IDXGIAdapter1 *adapter)
{
    ComPtr<ID3D12Device> device;
    check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "Create D3D12 device");
    return device;
}

struct Endpoint {
    const bool use12;
    ComPtr<ID3D11Device5> d11;
    ComPtr<ID3D11DeviceContext4> ctx11;
    ComPtr<ID3D11Buffer> upload11, readback11;
    ComPtr<ID3D12Device> d12;
    ComPtr<ID3D12CommandQueue> queue12;
    ComPtr<ID3D12CommandAllocator> allocator12;
    ComPtr<ID3D12GraphicsCommandList> list12;
    ComPtr<ID3D12Resource> upload12, readback12;
    ComPtr<ID3D12Fence> done12;
    Handle done_event;
    std::array<ComPtr<ID3D11Fence>, 2> fence11;
    std::array<ComPtr<ID3D12Fence>, 2> fence12;

    Endpoint(bool d3d12, IDXGIAdapter1 *adapter) : use12(d3d12)
    {
        if (use12) {
            d12 = create12(adapter);
            const D3D12_COMMAND_QUEUE_DESC desc{};
            check(d12->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue12)), "Create D3D12 queue");
        } else {
            ComPtr<ID3D11Device> device;
            ComPtr<ID3D11DeviceContext> context;
            check(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &device, nullptr, &context), "Create D3D11 device");
            check(device.As(&d11), "Query D3D11 device 5");
            check(context.As(&ctx11), "Query D3D11 context 4");
        }
    }

    void prepare_copy()
    {
        if (use12) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CreationNodeMask = heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = bytes;
            buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            check(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&upload12)), "Create D3D12 upload");
            void *mapped = nullptr;
            const D3D12_RANGE no_read{};
            check(upload12->Map(0, &no_read, &mapped), "Map D3D12 upload");
            auto *data = static_cast<uint32_t *>(mapped);
            for (UINT i = 0; i < bytes / sizeof(pattern); ++i)
                data[i] = pattern;
            upload12->Unmap(0, nullptr);
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            check(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&readback12)), "Create D3D12 readback");
            check(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator12)),
                  "Create D3D12 allocator");
            check(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator12.Get(), nullptr,
                                         IID_PPV_ARGS(&list12)), "Create D3D12 list");
            list12->CopyBufferRegion(readback12.Get(), 0, upload12.Get(), 0, bytes);
            check(list12->Close(), "Close D3D12 list");
            check(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done12)), "Create local D3D12 completion fence");
            done_event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            require(done_event.value != nullptr, "Create local D3D12 completion event");
        } else {
            std::array<uint32_t, bytes / sizeof(pattern)> words;
            words.fill(pattern);
            D3D11_BUFFER_DESC buffer{};
            buffer.ByteWidth = bytes;
            buffer.Usage = D3D11_USAGE_DEFAULT;
            const D3D11_SUBRESOURCE_DATA source = {words.data(), 0, 0};
            check(d11->CreateBuffer(&buffer, &source, &upload11), "Create D3D11 source");
            buffer.Usage = D3D11_USAGE_STAGING;
            buffer.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            check(d11->CreateBuffer(&buffer, nullptr, &readback11), "Create D3D11 readback");
        }
    }

    void copy()
    {
        if (use12) {
            ID3D12CommandList *lists[] = {list12.Get()};
            queue12->ExecuteCommandLists(1, lists);
            check(queue12->Signal(done12.Get(), 1), "Queue D3D12 local completion");
        } else {
            ctx11->CopyResource(readback11.Get(), upload11.Get());
        }
    }

    void flush()
    {
        if (!use12)
            ctx11->Flush();
    }

    void verify()
    {
        void *mapped = nullptr;
        if (use12) {
            check(done12->SetEventOnCompletion(1, done_event.value), "Register D3D12 local completion");
            require(WaitForSingleObject(done_event.value, timeout_ms) == WAIT_OBJECT_0, "D3D12 readback timed out");
            require(done12->GetCompletedValue() != UINT64_MAX, "D3D12 device removed");
            const D3D12_RANGE read = {0, bytes};
            check(readback12->Map(0, &read, &mapped), "Map D3D12 readback");
        } else {
            D3D11_MAPPED_SUBRESOURCE data{};
            check(ctx11->Map(readback11.Get(), 0, D3D11_MAP_READ, 0, &data), "Map D3D11 readback");
            mapped = data.pData;
        }
        bool correct = true;
        const auto *data = static_cast<const uint32_t *>(mapped);
        for (UINT i = 0; i < bytes / sizeof(pattern); ++i)
            correct &= data[i] == pattern;
        if (use12) {
            const D3D12_RANGE no_write{};
            readback12->Unmap(0, &no_write);
        } else {
            ctx11->Unmap(readback11.Get(), 0);
        }
        require(correct, "GPU readback mismatch");
    }

    void create_handoff(const SECURITY_ATTRIBUTES &inherit, HANDLE *shared)
    {
        if (use12) {
            check(d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12[0])), "Create D3D12 handoff fence");
            check(d12->CreateSharedHandle(fence12[0].Get(), &inherit, GENERIC_ALL, nullptr, shared), "Share D3D12 handoff");
        } else {
            check(d11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence11[0])), "Create D3D11 handoff fence");
            check(fence11[0]->CreateSharedHandle(&inherit, GENERIC_ALL, nullptr, shared), "Share D3D11 handoff");
        }
    }

    void open_fence(unsigned index, HANDLE shared)
    {
        if (use12)
            check(d12->OpenSharedHandle(shared, IID_PPV_ARGS(&fence12[index])), "Open shared fence in D3D12");
        else
            check(d11->OpenSharedFence(shared, IID_PPV_ARGS(&fence11[index])), "Open shared fence in D3D11");
    }

    void wait(unsigned index)
    {
        HRESULT hr = use12 ? queue12->Wait(fence12[index].Get(), 1) : ctx11->Wait(fence11[index].Get(), 1);
        check(hr, "Queue GPU wait");
    }

    void signal()
    {
        HRESULT hr = use12 ? queue12->Signal(fence12[0].Get(), 1) : ctx11->Signal(fence11[0].Get(), 1);
        check(hr, "Queue handoff signal");
    }

    UINT64 handoff_value()
    {
        return use12 ? fence12[0]->GetCompletedValue() : fence11[0]->GetCompletedValue();
    }
};

static HANDLE parse_handle(const wchar_t *arg)
{
    return reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(wcstoull(arg, nullptr, 10)));
}

static bool d3d12_arg(const wchar_t *arg)
{
    require(!wcscmp(arg, L"11") || !wcscmp(arg, L"12"), "Invalid API number");
    return !wcscmp(arg, L"12");
}

static void run_peer(bool use12, HANDLE shared, HANDLE ready, HANDLE done)
{
    auto adapter = virtio_adapter();
    Endpoint peer(use12, adapter.Get());
    peer.open_fence(0, shared);
    peer.prepare_copy();
    peer.wait(0);
    peer.copy();
    peer.flush();
    require(SetEvent(ready), "Notify producer that dependent work was queued");
    peer.verify();
    const UINT64 value = peer.handoff_value();
    printf("Consumer readback at handoff value %llu\n", static_cast<unsigned long long>(value));
    require(SetEvent(done), "Notify producer of dependent readback");
    require(value != UINT64_MAX, "Consumer fence reported device removal");
    require(value == 1, "Consumer completed before handoff");
}

static void run_producer(bool use12, const wchar_t *peer_api, const wchar_t *peer_exe)
{
    auto adapter = virtio_adapter();
    Endpoint producer(use12, adapter.Get());
    producer.prepare_copy();

    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    Handle shared, gate_shared;
    Handle ready{CreateEventW(&inherit, TRUE, FALSE, nullptr)};
    Handle done{CreateEventW(&inherit, TRUE, FALSE, nullptr)};
    require(ready.value && done.value, "Create peer events");
    producer.create_handoff(inherit, &shared.value);
    auto controller = use12 ? producer.d12 : create12(adapter.Get());
    ComPtr<ID3D12Fence> gate;
    check(controller->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&gate)), "Create held producer gate");
    check(controller->CreateSharedHandle(gate.Get(), &inherit, GENERIC_ALL, nullptr, &gate_shared.value),
          "Share held producer gate");
    producer.open_fence(1, gate_shared.value);

    wchar_t command[3 * MAX_PATH];
    const int length = swprintf(command, ARRAYSIZE(command), L"\"%ls\" --peer %ls %llu %llu %llu",
        peer_exe, peer_api, static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(shared.value)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(ready.value)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(done.value)));
    require(length > 0 && size_t(length) < ARRAYSIZE(command), "Format peer command");
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    require(CreateProcessW(peer_exe, command, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &child),
            "Launch cross-architecture consumer");
    Handle process{child.hProcess};
    CloseHandle(child.hThread);
    HANDLE ready_or_exit[] = {ready.value, process.value};
    require(WaitForMultipleObjects(ARRAYSIZE(ready_or_exit), ready_or_exit, FALSE, timeout_ms) == WAIT_OBJECT_0,
            "Consumer could not queue its GPU wait and copy");

    HANDLE done_or_exit[] = {done.value, process.value};
    DWORD before = WaitForMultipleObjects(ARRAYSIZE(done_or_exit), done_or_exit, FALSE, 150);
    DWORD held = WAIT_FAILED;
    UINT64 held_value = UINT64_MAX;
    try {
        LARGE_INTEGER frequency{}, begin{}, after_wait{}, after_copy{}, after_signal{}, after_flush{};
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&begin);
        producer.wait(1);
        QueryPerformanceCounter(&after_wait);
        producer.copy();
        QueryPerformanceCounter(&after_copy);
        producer.signal();
        QueryPerformanceCounter(&after_signal);
        producer.flush();
        QueryPerformanceCounter(&after_flush);
        if (frequency.QuadPart) {
            const double us = 1000000.0 / frequency.QuadPart;
            printf("Queued before gate release: wait_us=%.1f copy_us=%.1f signal_us=%.1f flush_us=%.1f\n",
                   (after_wait.QuadPart - begin.QuadPart) * us, (after_copy.QuadPart - after_wait.QuadPart) * us,
                   (after_signal.QuadPart - after_copy.QuadPart) * us, (after_flush.QuadPart - after_signal.QuadPart) * us);
        }
        held = WaitForMultipleObjects(ARRAYSIZE(done_or_exit), done_or_exit, FALSE, 150);
        held_value = producer.handoff_value();
        printf("Held: consumer-before=%lu consumer-after=%lu fence=%llu\n",
               static_cast<unsigned long>(before), static_cast<unsigned long>(held),
               static_cast<unsigned long long>(held_value));
    } catch (...) {
        check(gate->Signal(1), "Unblock producer after setup failure");
        throw;
    }
    check(gate->Signal(1), "CPU releases held producer on the submitting thread");
    producer.verify();
    const DWORD exited = WaitForSingleObject(process.value, timeout_ms);
    DWORD child_exit = ~0u;
    const UINT64 released_value = producer.handoff_value();
    if (exited != WAIT_OBJECT_0) {
        printf("Consumer did not exit after release: wait=%lu fence=%llu\n",
               static_cast<unsigned long>(exited), static_cast<unsigned long long>(released_value));
        TerminateProcess(process.value, 1);
        WaitForSingleObject(process.value, timeout_ms);
        throw std::runtime_error("Dependent work did not retire after release");
    }
    require(GetExitCodeProcess(process.value, &child_exit), "Query consumer exit");
    printf("Released: consumer-exit=%lu fence=%llu\n", static_cast<unsigned long>(child_exit),
           static_cast<unsigned long long>(released_value));
    require(held_value != UINT64_MAX, "Producer fence reported device removal");
    require(before == WAIT_TIMEOUT && held == WAIT_TIMEOUT && held_value == 0,
            "A GPU wait or signal escaped the held producer gate");
    require(child_exit == 0 && released_value == 1,
            "Dependent work did not retire after release");
}

static void run_held_wait(const wchar_t *ready_name, const wchar_t *cancel_name, bool exit_while_held)
{
    Handle ready{OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name)};
    Handle cancel{OpenEventW(SYNCHRONIZE, FALSE, cancel_name)};
    require(ready.value && cancel.value, "Open recovery events");

    auto adapter = virtio_adapter();
    Endpoint producer(false, adapter.Get());
    Endpoint consumer(false, adapter.Get());
    const SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, FALSE};
    Handle shared;
    producer.create_handoff(attributes, &shared.value);
    consumer.open_fence(0, shared.value);
    consumer.prepare_copy();
    consumer.wait(0);
    consumer.copy();
    consumer.flush();

    const auto try_readback = [&] {
        D3D11_MAPPED_SUBRESOURCE data{};
        const HRESULT hr = consumer.ctx11->Map(consumer.readback11.Get(), 0, D3D11_MAP_READ,
                                                D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
        if (SUCCEEDED(hr))
            consumer.ctx11->Unmap(consumer.readback11.Get(), 0);
        return hr;
    };
    require(try_readback() == DXGI_ERROR_WAS_STILL_DRAWING && producer.handoff_value() == 0,
            "Dependent readback was not held before restart");
    puts("Held D3D11 wait and dependent copy");
    require(SetEvent(ready.value), "Notify runner of held D3D11 wait");

    const ULONGLONG start = GetTickCount64();
    DWORD request = WAIT_TIMEOUT;
    while (GetTickCount64() - start < 55000 &&
           (request = WaitForSingleObject(cancel.value, 50)) == WAIT_TIMEOUT) {
        const HRESULT map = try_readback();
        const HRESULT reason = consumer.d11->GetDeviceRemovedReason();
        if (map != DXGI_ERROR_WAS_STILL_DRAWING || FAILED(reason)) {
            printf("After restart: Map=0x%08lx GetDeviceRemovedReason=0x%08lx\n",
                   static_cast<unsigned long>(map), static_cast<unsigned long>(reason));
            require(!exit_while_held &&
                    (reason == DXGI_ERROR_DEVICE_REMOVED || reason == DXGI_ERROR_DEVICE_RESET ||
                     map == DXGI_ERROR_DEVICE_REMOVED || map == DXGI_ERROR_DEVICE_RESET),
                    "Held readback retired without device loss");
            return;
        }
    }

    if (exit_while_held && request == WAIT_OBJECT_0 && producer.handoff_value() == 0 &&
        try_readback() == DXGI_ERROR_WAS_STILL_DRAWING) {
        puts("Exiting with the producer fence still at zero and dependent readback pending");
        ExitProcess(0);
    }

    producer.signal();
    producer.flush();
    const ULONGLONG release = GetTickCount64();
    while (GetTickCount64() - release < timeout_ms && try_readback() == DXGI_ERROR_WAS_STILL_DRAWING)
        Sleep(20);
    throw std::runtime_error(exit_while_held ? "Could not exit with a held D3D11 wait"
                                            : "Adapter restart did not retire the held D3D11 wait");
}

static UINT64 process_cpu()
{
    FILETIME created{}, exited{}, kernel{}, user{};
    require(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user),
            "Query process CPU time");
    const UINT64 kernel_ticks = (UINT64(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const UINT64 user_ticks = (UINT64(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    return kernel_ticks + user_ticks;
}

static void run_flush_cost()
{
    auto adapter = virtio_adapter();
    Endpoint endpoint(false, adapter.Get());
    endpoint.prepare_copy();

    const D3D11_QUERY_DESC descriptor{D3D11_QUERY_EVENT, 0};
    ComPtr<ID3D11Query> query;
    check(endpoint.d11->CreateQuery(&descriptor, &query), "Create flush completion query");

    const auto batch = [&] {
        LARGE_INTEGER first{}, last{};
        require(QueryPerformanceCounter(&first), "Start flush submission clock");
        for (unsigned i = 0; i < 32; ++i) {
            endpoint.copy();
            endpoint.flush();
        }
        endpoint.ctx11->End(query.Get());
        endpoint.flush();
        require(QueryPerformanceCounter(&last), "Read flush submission clock");

        BOOL complete = FALSE;
        const ULONGLONG start = GetTickCount64();
        HRESULT hr;
        do {
            hr = endpoint.ctx11->GetData(query.Get(), &complete, sizeof(complete),
                                         D3D11_ASYNC_GETDATA_DONOTFLUSH);
            check(hr, "Get flush completion query");
            if (hr != S_OK || !complete)
                Sleep(1);
        } while ((hr != S_OK || !complete) && GetTickCount64() - start < timeout_ms);
        require(hr == S_OK && complete, "Flush completion query timed out");
        return last.QuadPart - first.QuadPart;
    };

    batch();
    LARGE_INTEGER frequency{}, start{}, stop{};
    require(QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&start), "Start wall clock");
    const UINT64 cpu = process_cpu();
    constexpr unsigned batches = 32;
    LONGLONG submit_ticks = 0;
    for (unsigned i = 0; i < batches; ++i)
        submit_ticks += batch();
    const UINT64 cpu_elapsed = process_cpu() - cpu;
    require(QueryPerformanceCounter(&stop), "Read wall clock");
    endpoint.verify();
    printf("Ordinary flushes=%u submit_ms=%.3f wall_ms=%.3f cpu_ms=%.3f\n", batches * 33,
           submit_ticks * 1000.0 / frequency.QuadPart,
           (stop.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart, cpu_elapsed / 10000.0);
}

static void fence_boundary(const char *stage)
{
    fprintf(stderr, "Probe fence boundary: %s\n", stage);
    fflush(stderr);
}

static void run_signal_boundary()
{
    auto adapter = virtio_adapter();
    Endpoint producer(false, adapter.Get());
    producer.prepare_copy();

    fence_boundary("ordinary work and flush begin");
    producer.copy();
    producer.flush();
    fence_boundary("ordinary work and flush end");

    fence_boundary("empty flush begin");
    producer.flush();
    fence_boundary("empty flush end");

    ComPtr<ID3D11Fence> local;
    fence_boundary("local fence create begin");
    check(producer.d11->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&local)),
          "Create local D3D11 fence");
    fence_boundary("local fence create end");

    Handle local_done{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    require(local_done.value != nullptr, "Create local fence event");
    check(local->SetEventOnCompletion(1, local_done.value), "Arm local fence event");
    producer.copy();
    fence_boundary("local fence signal begin");
    check(producer.ctx11->Signal(local.Get(), 1), "Signal local D3D11 fence");
    fence_boundary("local fence signal end");
    DWORD result = WaitForSingleObject(local_done.value, 250);
    if (result == WAIT_TIMEOUT) {
        fence_boundary("local fence follow-up flush");
        producer.flush();
        result = WaitForSingleObject(local_done.value, timeout_ms);
    }
    require(result == WAIT_OBJECT_0 && local->GetCompletedValue() == 1, "Local D3D11 fence did not complete");

    const SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, FALSE};
    Handle shared;
    fence_boundary("shared fence create and export begin");
    producer.create_handoff(attributes, &shared.value);
    fence_boundary("shared fence create and export end");
    Handle shared_done{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    require(shared_done.value != nullptr, "Create shared fence event");

    Endpoint consumer(false, adapter.Get());
    fence_boundary("shared fence open begin");
    consumer.open_fence(0, shared.value);
    fence_boundary("shared fence open end");
    check(consumer.fence11[0]->SetEventOnCompletion(1, shared_done.value), "Arm shared fence event");
    producer.copy();
    fence_boundary("shared fence signal begin");
    producer.signal();
    fence_boundary("shared fence signal end");
    result = WaitForSingleObject(shared_done.value, 250);
    if (result == WAIT_TIMEOUT) {
        fence_boundary("shared fence follow-up flush");
        producer.flush();
        result = WaitForSingleObject(shared_done.value, timeout_ms);
    }
    require(result == WAIT_OBJECT_0 && consumer.handoff_value() == 1, "Shared D3D11 fence did not complete");
    producer.verify();
    puts("PASS: producer-only D3D11 signals completed on local and shared fences");
}

static void check_public_fence_caps(VkInstance instance, PFN_vkGetInstanceProcAddr get_proc)
{
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_proc(instance, "vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get_proc(instance, "vkGetPhysicalDeviceProperties"));
    auto get_external = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        get_proc(instance, "vkGetPhysicalDeviceExternalSemaphoreProperties"));
    require(enumerate && get_props && get_external, "Resolve Vulkan capability queries");
    uint32_t count = 0;
    require(enumerate(instance, &count, nullptr) == VK_SUCCESS && count, "Count Vulkan physical devices");
    std::vector<VkPhysicalDevice> devices(count);
    require(enumerate(instance, &count, devices.data()) == VK_SUCCESS, "Enumerate Vulkan physical devices");

    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties properties{};
        get_props(devices[i], &properties);
        if (!strstr(properties.deviceName, "Virtio-GPU Venus"))
            continue;
        VkSemaphoreTypeCreateInfo timeline{};
        timeline.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkPhysicalDeviceExternalSemaphoreInfo info{};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        info.pNext = &timeline;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        VkExternalSemaphoreProperties result{};
        result.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        get_external(devices[i], &info, &result);
        printf("Public Vulkan D3D12 fence features=0x%x compatible=0x%x\n",
               result.externalSemaphoreFeatures, result.compatibleHandleTypes);
        require(!result.externalSemaphoreFeatures && !result.compatibleHandleTypes,
                "Public fence capabilities should be disabled");
        return;
    }
    throw std::runtime_error("Venus Vulkan device is missing");
}

static void run_public_fence_caps()
{
    HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
    require(loader != nullptr, "Load Vulkan loader");
    auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        reinterpret_cast<void *>(GetProcAddress(loader, "vkGetInstanceProcAddr")));
    require(get_proc != nullptr, "Resolve Vulkan loader entry point");
    auto create = reinterpret_cast<PFN_vkCreateInstance>(get_proc(VK_NULL_HANDLE, "vkCreateInstance"));
    require(create != nullptr, "Resolve Vulkan instance creation");

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    require(create(&info, nullptr, &instance) == VK_SUCCESS, "Create Vulkan capability query instance");
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get_proc(instance, "vkDestroyInstance"));
    require(destroy != nullptr, "Resolve Vulkan instance destruction");
    try {
        check_public_fence_caps(instance, get_proc);
    } catch (...) {
        destroy(instance, nullptr);
        throw;
    }
    destroy(instance, nullptr);
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        if (argc == 6 && !wcscmp(argv[1], L"--peer")) {
            run_peer(d3d12_arg(argv[2]), parse_handle(argv[3]), parse_handle(argv[4]), parse_handle(argv[5]));
        } else if (argc == 4 && !wcscmp(argv[1], L"--restart-wait")) {
            run_held_wait(argv[2], argv[3], false);
            puts("PASS: a pending D3D11 GPU wait retired on adapter restart");
        } else if (argc == 4 && !wcscmp(argv[1], L"--exit-held")) {
            run_held_wait(argv[2], argv[3], true);
        } else if (argc == 2 && !wcscmp(argv[1], L"--flush-cost")) {
            run_flush_cost();
        } else if (argc == 2 && !wcscmp(argv[1], L"--signal-boundary")) {
            run_signal_boundary();
        } else if (argc == 2 && !wcscmp(argv[1], L"--public-fence-caps")) {
            run_public_fence_caps();
        } else if (argc == 4) {
            d3d12_arg(argv[2]);
            run_producer(d3d12_arg(argv[1]), argv[2], argv[3]);
            puts("PASS: held fence ordered the GPU readback, and the submitting thread released it");
        } else {
            return 2;
        }
        return 0;
    } catch (const std::exception &error) {
        printf("FAIL: %s\n", error.what());
        return 1;
    }
}
