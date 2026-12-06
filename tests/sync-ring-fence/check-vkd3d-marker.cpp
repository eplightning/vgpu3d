#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;

struct DeviceFactory : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE InitializeFromGlobalState() = 0;
    virtual HRESULT STDMETHODCALLTYPE ApplyToGlobalState() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetFlags(UINT) = 0;
    virtual UINT STDMETHODCALLTYPE GetFlags() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConfigurationInterface(REFCLSID, REFIID, void **) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnableExperimentalFeatures(UINT, const IID *, void *, UINT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateDevice(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **) = 0;
};

struct VulkanInterop : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDXGIAdapter(REFIID, void **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInstanceExtensions(UINT *, const char **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceExtensions(UINT *, const char **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFeatures(const VkPhysicalDeviceFeatures2 **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanHandles(VkInstance *, VkPhysicalDevice *, VkDevice *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanQueueInfo(ID3D12CommandQueue *, VkQueue *, UINT32 *) = 0;
    virtual void STDMETHODCALLTYPE GetVulkanImageLayout(ID3D12Resource *, D3D12_RESOURCE_STATES, VkImageLayout *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanResourceInfo(ID3D12Resource *, UINT64 *, UINT64 *) = 0;
    virtual HRESULT STDMETHODCALLTYPE LockCommandQueue(ID3D12CommandQueue *) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnlockCommandQueue(ID3D12CommandQueue *) = 0;
};

namespace {

void check(bool ok, const char *what)
{
    if (!ok)
        throw std::runtime_error(what);
}

void hr(HRESULT result, const char *what)
{
    if (FAILED(result)) {
        std::fprintf(stderr, "%s returned 0x%08lx\n", what, result);
        throw std::runtime_error(what);
    }
}

template <typename T, typename P>
T function(P address, const char *name)
{
    check(address != nullptr, name);
    static_assert(sizeof(T) == sizeof(P));
    T result;
    std::memcpy(&result, &address, sizeof(result));
    return result;
}

constexpr GUID factory_class{0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};
constexpr GUID factory_iid{0x61f307d3, 0xd34e, 0x4e7c, {0x83, 0x74, 0x3b, 0xa4, 0xde, 0x23, 0xcc, 0xcb}};
constexpr GUID interop_iid{0x39da4e09, 0xbd1c, 0x4198, {0x9f, 0xae, 0x86, 0xbb, 0xe3, 0xbe, 0x41, 0xfd}};
constexpr uint32_t copied_word = 0x91a2bc35;

using GetInterface = HRESULT (WINAPI *)(REFCLSID, REFIID, void **);
using CreateFactory = HRESULT (WINAPI *)(REFIID, void **);
using Marker = LONG (WINAPI *)(VkQueue, HANDLE, uint32_t *, uint32_t *, uint32_t *);

#ifdef _WIN64
constexpr const wchar_t *dxgi_name = L"dxvk_dxgi.dll";
constexpr const wchar_t *core_name = L"vkd3d_d3d12core.dll";
constexpr const wchar_t *venus_name = L"vulkan_virtio.dll";
#else
constexpr const wchar_t *dxgi_name = L"dxvk32_dxgi.dll";
constexpr const wchar_t *core_name = L"vkd3d32_d3d12core.dll";
constexpr const wchar_t *venus_name = L"vulkan_virtio32.dll";
#endif

struct Handle {
    HANDLE value;
    explicit Handle(HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr)) : value(handle)
    {
        check(value != nullptr, "invalid Windows event or fence handle");
    }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    ~Handle() { CloseHandle(value); }
};

ComPtr<ID3D12Device> create_device(HMODULE dxgi, HMODULE core)
{
    check(dxgi && core, "find loaded DXVK and vkd3d core");
    ComPtr<IDXGIFactory1> dxgi_factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<DeviceFactory> d3d_factory;
    ComPtr<ID3D12Device> device;
    hr(function<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"), "CreateDXGIFactory1 export")
        (IID_PPV_ARGS(&dxgi_factory)), "CreateDXGIFactory1");
    std::puts("Created DXVK factory.");
    hr(dxgi_factory->EnumAdapters1(0, &adapter), "EnumAdapters1");
    DXGI_ADAPTER_DESC1 desc{};
    hr(adapter->GetDesc1(&desc), "GetDesc1");
    std::printf("DXVK adapter: %ls\n", desc.Description);
    void *factory = nullptr;
    hr(function<GetInterface>(GetProcAddress(core, "D3D12GetInterface"), "D3D12GetInterface export")
        (factory_class, factory_iid, &factory), "D3D12GetInterface");
    d3d_factory.Attach(static_cast<DeviceFactory *>(factory));
    std::puts("Acquired vkd3d device factory.");
    check(d3d_factory && adapter, "vkd3d factory or adapter is missing");
    hr(d3d_factory->CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device,
                                 reinterpret_cast<void **>(device.GetAddressOf())), "CreateDevice");
    std::puts("Created vkd3d device.");
    return device;
}

ComPtr<ID3D12Resource> buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(copied_word);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> resource;
    hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                      IID_PPV_ARGS(&resource)), "CreateCommittedResource");
    return resource;
}

void run(const wchar_t *icd_path)
{
    const HMODULE icd = LoadLibraryExW(icd_path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                         LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!icd)
        std::fprintf(stderr, "LoadLibraryExW failed with Windows error %lu\n", GetLastError());
    check(icd != nullptr, "load private Venus");
    check(GetModuleHandleW(L"vulkan-1.dll") == icd, "verify private Vulkan module");
    const auto negotiate = function<PFN_vkNegotiateLoaderICDInterfaceVersion>(
        GetProcAddress(icd, "vk_icdNegotiateLoaderICDInterfaceVersion"), "ICD negotiation export");
    uint32_t version = 5;
    check(negotiate(&version) == VK_SUCCESS, "ICD negotiation");
    std::printf("Private Venus loaded directly, ICD interface %u\n", version);

    auto device = create_device(LoadLibraryW(dxgi_name), LoadLibraryW(core_name));
    ComPtr<VulkanInterop> interop;
    hr(device->QueryInterface(interop_iid, reinterpret_cast<void **>(interop.GetAddressOf())),
       "QueryInterface ID3D12DXVKInteropDevice");

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    ComPtr<ID3D12CommandQueue> queue;
    hr(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice vk_device;
    VkQueue vk_queue;
    UINT32 family;
    hr(interop->GetVulkanHandles(&instance, &physical, &vk_device), "GetVulkanHandles");
    hr(interop->GetVulkanQueueInfo(queue.Get(), &vk_queue, &family), "GetVulkanQueueInfo");
    check(instance && physical && vk_device && vk_queue &&
          valid_loader_magic_value(instance) && valid_loader_magic_value(physical) &&
          valid_loader_magic_value(vk_device) && valid_loader_magic_value(vk_queue),
          "vkd3d did not return native ICD handles");

    auto get_instance = function<PFN_vkGetInstanceProcAddr>(GetProcAddress(icd, "vkGetInstanceProcAddr"),
                                                           "vkGetInstanceProcAddr");
    auto get_device = function<PFN_vkGetDeviceProcAddr>(get_instance(instance, "vkGetDeviceProcAddr"),
                                                       "vkGetDeviceProcAddr");
    auto get_properties = function<PFN_vkGetPhysicalDeviceProperties2>(
        get_instance(instance, "vkGetPhysicalDeviceProperties2"), "vkGetPhysicalDeviceProperties2");
    VkPhysicalDeviceDriverProperties driver{};
    driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &driver;
    get_properties(physical, &properties);
    check(driver.driverID == VK_DRIVER_ID_MESA_VENUS, "vkd3d did not select Venus");
    std::printf("vkd3d device: %s, queue family %u\n", properties.properties.deviceName, family);

    auto arm = function<Marker>(GetProcAddress(icd, "vgpuProbeQueueMarker"), "vgpuProbeQueueMarker");
    auto create_semaphore = function<PFN_vkCreateSemaphore>(get_device(vk_device, "vkCreateSemaphore"),
                                                           "vkCreateSemaphore");
    auto destroy_semaphore = function<PFN_vkDestroySemaphore>(get_device(vk_device, "vkDestroySemaphore"),
                                                             "vkDestroySemaphore");
    auto submit = function<PFN_vkQueueSubmit2>(get_device(vk_device, "vkQueueSubmit2"), "vkQueueSubmit2");
    auto signal = function<PFN_vkSignalSemaphore>(get_device(vk_device, "vkSignalSemaphore"), "vkSignalSemaphore");

    auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    void *data;
    const D3D12_RANGE empty{};
    hr(upload->Map(0, &empty, &data), "map upload");
    std::memcpy(data, &copied_word, sizeof(copied_word));
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
       "CreateCommandAllocator");
    hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                 IID_PPV_ARGS(&list)), "CreateCommandList");
    list->CopyBufferRegion(readback.Get(), 0, upload.Get(), 0, sizeof(copied_word));
    hr(list->Close(), "close copy command list");

    Handle marker_event;
    Handle fence_event;
    VkSemaphoreTypeCreateInfo timeline{};
    timeline.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo semaphore_info{};
    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphore_info.pNext = &timeline;
    VkSemaphore hold;
    check(create_semaphore(vk_device, &semaphore_info, nullptr, &hold) == VK_SUCCESS, "create timeline semaphore");

    VkSemaphoreSubmitInfo wait{};
    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    wait.semaphore = hold;
    wait.value = 1;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 hold_submit{};
    hold_submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    hold_submit.waitSemaphoreInfoCount = 1;
    hold_submit.pWaitSemaphoreInfos = &wait;
    hr(interop->LockCommandQueue(queue.Get()), "lock for Vulkan wait");
    const VkResult submitted = submit(vk_queue, 1, &hold_submit, VK_NULL_HANDLE);
    hr(interop->UnlockCommandQueue(queue.Get()), "unlock after Vulkan wait");
    check(submitted == VK_SUCCESS, "submit Vulkan wait");

    ID3D12CommandList *lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    const HRESULT signal_status = queue->Signal(fence.Get(), 1);
    const HRESULT registered = fence->SetEventOnCompletion(1, fence_event.value);
    LARGE_INTEGER frequency, begin, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    const HRESULT locked = interop->LockCommandQueue(queue.Get());
    QueryPerformanceCounter(&end);
    uint32_t ring = 0, sequence = 0, pending = 0;
    LONG marker_status = -1;
    HRESULT unlocked = E_FAIL;
    if (SUCCEEDED(locked)) {
        marker_status = arm(vk_queue, marker_event.value, &ring, &sequence, &pending);
        unlocked = interop->UnlockCommandQueue(queue.Get());
    }
    const DWORD marker_before = WaitForSingleObject(marker_event.value, 100);
    const UINT64 fence_before = fence->GetCompletedValue();
    std::printf("Arm: ring=%u seqno=%u decode_pending=%u status=0x%08lx, queue lock %.1f us\n",
                ring, sequence, pending, marker_status,
                1e6 * (end.QuadPart - begin.QuadPart) / frequency.QuadPart);
    std::printf("Before release: marker=%lu D3D12 fence=%llu\n", marker_before,
                static_cast<unsigned long long>(fence_before));

    VkSemaphoreSignalInfo release{};
    release.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
    release.semaphore = hold;
    release.value = 1;
    check(signal(vk_device, &release) == VK_SUCCESS, "release Vulkan wait");
    hr(locked, "lock after D3D12 submission");
    hr(unlocked, "unlock after marker");
    hr(signal_status, "signal D3D12 fence");
    hr(registered, "register D3D12 fence event");
    check(WaitForSingleObject(fence_event.value, 5000) == WAIT_OBJECT_0, "D3D12 fence after release");
    destroy_semaphore(vk_device, hold, nullptr);
    check(marker_status == 0, "arm marker");
    check(marker_before == WAIT_TIMEOUT && fence_before == 0, "completion before GPU work was released");
    check(WaitForSingleObject(marker_event.value, 5000) == WAIT_OBJECT_0, "marker after release");
    D3D12_RANGE read{0, sizeof(copied_word)};
    hr(readback->Map(0, &read, &data), "map readback");
    uint32_t word;
    std::memcpy(&word, data, sizeof(word));
    readback->Unmap(0, &empty);
    check(word == copied_word, "D3D12 copy readback mismatch");
    std::puts("PASS: Marker and native D3D12 fence completed after releasing the vkd3d queue.");
}

using Clock = std::chrono::steady_clock;

uint64_t process_cpu_ticks()
{
    FILETIME create, exit, kernel, user;
    check(GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user), "GetProcessTimes");
    const auto ticks = [](FILETIME time) {
        return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return ticks(kernel) + ticks(user);
}

void measure_fence(ID3D12CommandQueue *queue, ID3D12Fence *producer, ID3D12Fence *observer, uint64_t start)
{
    Handle done;
    const auto sample = [&](uint64_t value) {
        hr(observer->SetEventOnCompletion(value, done.value), "register fence latency event");
        const auto begin = Clock::now();
        hr(queue->Signal(producer, value), "queue fence latency signal");
        check(WaitForSingleObject(done.value, 3000) == WAIT_OBJECT_0, "fence latency signal timed out");
        return std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
    };
    for (uint64_t i = 1; i <= 8; ++i)
        sample(start + i);

    std::array<double, 128> latency{};
    const auto begin = Clock::now();
    const uint64_t cpu_begin = process_cpu_ticks();
    for (size_t i = 0; i < latency.size(); ++i)
        latency[i] = sample(start + 9 + i);
    const uint64_t cpu_end = process_cpu_ticks();
    const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    std::sort(latency.begin(), latency.end());
    std::printf("Queue signal to CPU event: n=%zu median=%.1f us p95=%.1f us max=%.1f us wall=%.2f ms process CPU=%.2f ms\n",
                latency.size(), (latency[63] + latency[64]) / 2, latency[121], latency.back(),
                elapsed, (cpu_end - cpu_begin) / 10000.0);
}

ComPtr<ID3D12Fence> exchange_handle(ID3D12Device *device, ID3D12Fence *fence)
{
    HANDLE handle = nullptr;
    hr(device->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, &handle), "vkd3d CreateSharedHandle");
    ComPtr<ID3D12Fence> opened;
    const HRESULT result = device->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    CloseHandle(handle);
    hr(result, "vkd3d OpenSharedHandle");
    return opened;
}

void check_shared_queues(ID3D12Device *device, ID3D12CommandQueue *producer, ID3D12CommandQueue *consumer,
                         ID3D12Fence *created, ID3D12Fence *opened, ID3D12Fence *reopened, uint64_t initial)
{
    auto upload = buffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const D3D12_RANGE empty{};
    void *data = nullptr;
    hr(upload->Map(0, &empty, &data), "map vkd3d upload");
    std::memcpy(data, &copied_word, sizeof(copied_word));
    upload->Unmap(0, nullptr);

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> copy;
    hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "create copy allocator");
    hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                 IID_PPV_ARGS(&copy)), "create copy list");
    copy->CopyBufferRegion(readback.Get(), 0, upload.Get(), 0, sizeof(copied_word));
    hr(copy->Close(), "close copy list");

    ComPtr<ID3D12Fence> gate, done;
    hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "create producer gate");
    hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)), "create queue completion fence");
    Handle completed;
    hr(done->SetEventOnCompletion(1, completed.value), "register consumer completion");
    hr(producer->Wait(gate.Get(), 1), "hold vkd3d producer");
    ID3D12CommandList *lists[] = {copy.Get()};
    producer->ExecuteCommandLists(1, lists);
    hr(producer->Signal(created, initial + 1), "queue producer shared signal");
    hr(consumer->Wait(reopened, initial + 1), "queue consumer wait on re-exported fence");
    hr(consumer->Signal(done.Get(), 1), "queue consumer completion");
    const DWORD held = WaitForSingleObject(completed.value, 10);
    const uint64_t held_value = reopened->GetCompletedValue();
    hr(gate->Signal(1), "release vkd3d producer");
    check(held == WAIT_TIMEOUT && held_value == initial, "vkd3d consumer passed a held fence");
    check(WaitForSingleObject(completed.value, 3000) == WAIT_OBJECT_0, "vkd3d consumer did not finish");

    const D3D12_RANGE read{0, sizeof(copied_word)};
    hr(readback->Map(0, &read, &data), "map vkd3d readback");
    uint32_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    readback->Unmap(0, &empty);
    check(word == copied_word, "copy did not retire before shared signal");

    hr(done->SetEventOnCompletion(2, completed.value), "register return completion");
    hr(consumer->Signal(opened, initial + 2), "queue return signal on imported fence");
    hr(producer->Wait(created, initial + 2), "queue wait on original fence");
    hr(producer->Signal(done.Get(), 2), "queue producer completion");
    check(WaitForSingleObject(completed.value, 3000) == WAIT_OBJECT_0, "vkd3d return wait did not finish");
    check(created->GetCompletedValue() == initial + 2 && reopened->GetCompletedValue() == initial + 2,
          "shared vkd3d interfaces did not observe the return signal");
    std::puts("PASS: vkd3d queues exchanged signals through a re-exported ID3D12Fence and the copy matched.");
}

void log_nt_failure(NTSTATUS result, const char *operation)
{
    if (result)
        std::fprintf(stderr, "%s returned 0x%08lx\n", operation, static_cast<unsigned long>(result));
}

void nt_status(NTSTATUS result, const char *operation)
{
    if (result) {
        log_nt_failure(result, operation);
        throw std::runtime_error(operation);
    }
}

struct WddmFenceObserver {
    D3DKMT_HANDLE adapter = 0;
    D3DKMT_HANDLE device = 0;
    D3DKMT_HANDLE fence = 0;
    const void *value = nullptr;
    PFND3DKMT_CLOSEADAPTER close_adapter = nullptr;
    PFND3DKMT_DESTROYDEVICE close_device = nullptr;
    PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT close_fence = nullptr;
    PFND3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = nullptr;

    void open(LUID luid, HANDLE shared)
    {
        const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        const auto open_adapter = function<PFND3DKMT_OPENADAPTERFROMLUID>(
            GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"), "D3DKMTOpenAdapterFromLuid");
        const auto create_device = function<PFND3DKMT_CREATEDEVICE>(
            GetProcAddress(gdi, "D3DKMTCreateDevice"), "D3DKMTCreateDevice");
        const auto open_fence = function<PFND3DKMT_OPENSYNCOBJECTFROMNTHANDLE2>(
            GetProcAddress(gdi, "D3DKMTOpenSyncObjectFromNtHandle2"), "D3DKMTOpenSyncObjectFromNtHandle2");
        close_adapter = function<PFND3DKMT_CLOSEADAPTER>(
            GetProcAddress(gdi, "D3DKMTCloseAdapter"), "D3DKMTCloseAdapter");
        close_device = function<PFND3DKMT_DESTROYDEVICE>(
            GetProcAddress(gdi, "D3DKMTDestroyDevice"), "D3DKMTDestroyDevice");
        close_fence = function<PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT>(
            GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject"), "D3DKMTDestroySynchronizationObject");
        wait = function<PFND3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU>(
            GetProcAddress(gdi, "D3DKMTWaitForSynchronizationObjectFromCpu"),
            "D3DKMTWaitForSynchronizationObjectFromCpu");

        D3DKMT_OPENADAPTERFROMLUID adapter_args{};
        adapter_args.AdapterLuid = luid;
        nt_status(open_adapter(&adapter_args), "open WDDM timing adapter");
        adapter = adapter_args.hAdapter;

        D3DKMT_CREATEDEVICE device_args{};
        device_args.hAdapter = adapter;
        nt_status(create_device(&device_args), "create WDDM timing device");
        device = device_args.hDevice;

        D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 fence_args{};
        fence_args.hNtHandle = shared;
        fence_args.hDevice = device;
        fence_args.Flags.NoGPUAccess = 1;
        nt_status(open_fence(&fence_args), "open shared WDDM timing fence");
        fence = fence_args.hSyncObject;
        value = fence_args.MonitoredFence.FenceValueCPUVirtualAddress;
        check(value != nullptr, "shared WDDM fence has no mapped value");
    }

    void arm(HANDLE event, uint64_t target) const
    {
        D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU args{};
        args.hDevice = device;
        args.ObjectCount = 1;
        args.ObjectHandleArray = &fence;
        args.FenceValueArray = &target;
        args.hAsyncEvent = event;
        nt_status(wait(&args), "register native WDDM fence event");
    }

    uint64_t read() const
    {
        uint64_t observed = 0;
        check(ReadProcessMemory(GetCurrentProcess(), value, &observed, sizeof(observed), nullptr),
              "read the native WDDM fence value");
        return observed;
    }

    ~WddmFenceObserver()
    {
        if (fence) {
            D3DKMT_DESTROYSYNCHRONIZATIONOBJECT args{fence};
            log_nt_failure(close_fence(&args), "close WDDM timing fence");
        }
        if (device) {
            D3DKMT_DESTROYDEVICE args{device};
            log_nt_failure(close_device(&args), "close WDDM timing device");
        }
        if (adapter) {
            D3DKMT_CLOSEADAPTER args{adapter};
            log_nt_failure(close_adapter(&args), "close WDDM timing adapter");
        }
    }
};

struct TimerResolution {
    using Period = UINT (WINAPI *)(UINT);
    HMODULE winmm = nullptr;
    Period end = nullptr;

    void request()
    {
        winmm = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        check(winmm != nullptr, "load winmm for timer resolution");
        const auto begin = function<Period>(GetProcAddress(winmm, "timeBeginPeriod"), "timeBeginPeriod");
        const auto end_period = function<Period>(GetProcAddress(winmm, "timeEndPeriod"), "timeEndPeriod");
        const UINT result = begin(1);
        std::printf("timeBeginPeriod(1) returned %u\n", result);
        check(result == 0, "request 1 ms timer resolution");
        end = end_period;
    }

    ~TimerResolution()
    {
        if (end)
            end(1);
        if (winmm)
            FreeLibrary(winmm);
    }
};

template <size_t count>
void print_latency(const char *label, std::array<double, count> &values)
{
    std::sort(values.begin(), values.end());
    std::printf("%s: n=%zu median=%.1f us p95=%.1f us min=%.1f us max=%.1f us\n",
                label, count, (values[(count - 1) / 2] + values[count / 2]) / 2,
                values[(count * 95 + 99) / 100 - 1], values.front(), values.back());
}

double us(Clock::duration elapsed)
{
    return std::chrono::duration<double, std::micro>(elapsed).count();
}

void CALLBACK complete_timer(PTP_CALLBACK_INSTANCE, void *event, PTP_TIMER)
{
    SetEvent(static_cast<HANDLE>(event));
}

void measure_timer()
{
    Handle done;
    const PTP_TIMER timer = CreateThreadpoolTimer(complete_timer, done.value, nullptr);
    check(timer != nullptr, "create timer calibration");
    bool complete = true;
    for (const int64_t delay : {1LL, 10001LL}) {
        std::array<double, 8> samples{};
        ULARGE_INTEGER relative{};
        relative.QuadPart = static_cast<uint64_t>(-delay);
        FILETIME due{relative.LowPart, relative.HighPart};
        for (auto &sample : samples) {
            const auto begin = Clock::now();
            SetThreadpoolTimer(timer, &due, 0, 0);
            complete = WaitForSingleObject(done.value, 2000) == WAIT_OBJECT_0;
            sample = us(Clock::now() - begin);
            if (!complete)
                break;
        }
        if (!complete)
            break;
        print_latency(delay == 1 ? "Threadpool timer (immediate)" : "Threadpool timer (1 ms)", samples);
    }
    SetThreadpoolTimer(timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    CloseThreadpoolTimer(timer);
    check(complete, "timer calibration timed out");
}

void measure_paired_fence(ID3D12CommandQueue *queue, ID3D12Fence *producer, ID3D12Fence *observer,
                          WddmFenceObserver &native, uint64_t &target, bool gpu)
{
    constexpr size_t samples = 64;
    std::array<double, samples> call{}, wddm{}, application{}, difference{};
    Handle wddm_done, app_done;
    const HANDLE events[] = {wddm_done.value, app_done.value};
    size_t app_first = 0;
    const uint64_t cpu_begin = process_cpu_ticks();
    const auto begin = Clock::now();
    for (size_t i = 0; i < samples; ++i) {
        const uint64_t value = ++target;
        native.arm(wddm_done.value, value);
        hr(observer->SetEventOnCompletion(value, app_done.value), "register vkd3d fence event");

        const auto submitted = Clock::now();
        hr(gpu ? queue->Signal(producer, value) : producer->Signal(value), "signal measured fence");
        const auto returned = Clock::now();
        const DWORD first = WaitForMultipleObjects(2, events, FALSE, 3000);
        const auto first_wake = Clock::now();
        check(first == WAIT_OBJECT_0 || first == WAIT_OBJECT_0 + 1, "first fence observer timed out");
        const bool first_is_native = first == WAIT_OBJECT_0;
        check(WaitForSingleObject(events[first_is_native ? 1 : 0], 3000) == WAIT_OBJECT_0,
              "second fence observer timed out");
        const auto second_wake = Clock::now();

        const auto kernel_time = first_is_native ? first_wake : second_wake;
        const auto app_time = first_is_native ? second_wake : first_wake;
        call[i] = us(returned - submitted);
        wddm[i] = us(kernel_time - submitted);
        application[i] = us(app_time - submitted);
        difference[i] = us(app_time - kernel_time);
        app_first += !first_is_native;
        check(native.read() == value && observer->GetCompletedValue() == value,
              "WDDM and vkd3d observed different fence values");
    }
    const uint64_t cpu_end = process_cpu_ticks();
    const double wall = us(Clock::now() - begin) / 1000.0;
    std::printf("%s signal cases: wall=%.2f ms process CPU=%.2f ms application event observed first=%zu/%zu\n",
                gpu ? "GPU" : "CPU", wall, (cpu_end - cpu_begin) / 10000.0, app_first, samples);
    print_latency("Signal API duration", call);
    print_latency("Signal to WDDM event", wddm);
    print_latency("Signal to vkd3d event", application);
    print_latency("vkd3d minus WDDM event (observed)", difference);
}

void measure_shared_fence_path(ID3D12Device *device, ID3D12CommandQueue *queue,
                                ID3D12Fence *fence, ID3D12Fence *observer,
                                uint64_t target, bool high_resolution)
{
    WddmFenceObserver native;
    {
        HANDLE shared = nullptr;
        hr(device->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, &shared), "export WDDM observation fence");
        const Handle handle(shared);
        native.open(device->GetAdapterLuid(), handle.value);
    }
    check(native.read() == target && observer->GetCompletedValue() == target, "timing fence initial value differs");
    TimerResolution timer;
    if (high_resolution)
        timer.request();
    else
        std::puts("Default timer resolution.");
    measure_timer();
    measure_paired_fence(queue, fence, observer, native, target, false);
    measure_paired_fence(queue, fence, observer, native, target, true);
    std::puts("PASS: paired WDDM and vkd3d event timing.");
}

enum class FenceRun { regular, shared, timing, timing_1ms };

void run_installed_fences(FenceRun mode)
{
    const bool shared = mode != FenceRun::regular;
    const HMODULE core = LoadLibraryExW(core_name, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                                                            LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE dxgi = LoadLibraryExW(dxgi_name, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                                                            LOAD_LIBRARY_SEARCH_SYSTEM32);
    wchar_t core_path[1024]{};
    check(core && GetModuleFileNameW(core, core_path, std::size(core_path)), "locate the bundled vkd3d core");
    std::printf("vkd3d core: %ls\n", core_path);
    auto device = create_device(dxgi, core);
    ComPtr<VulkanInterop> interop;
    hr(device->QueryInterface(interop_iid, reinterpret_cast<void **>(interop.GetAddressOf())),
       "verify raw vkd3d device");
    const HMODULE venus = GetModuleHandleW(venus_name);
    wchar_t venus_path[1024]{};
    check(venus && GetModuleFileNameW(venus, venus_path, std::size(venus_path)), "locate the installed Venus ICD");
    std::printf("Venus ICD: %ls\n", venus_path);

    D3D12_COMMAND_QUEUE_DESC desc{};
    ComPtr<ID3D12CommandQueue> producer;
    hr(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&producer)), "create vkd3d producer queue");
    constexpr uint64_t initial = 0x400000000ULL;
    ComPtr<ID3D12Fence> fence;
    hr(device->CreateFence(initial, shared ? D3D12_FENCE_FLAG_SHARED : D3D12_FENCE_FLAG_NONE,
                           IID_PPV_ARGS(&fence)), "vkd3d CreateFence");
    if (!shared) {
        measure_fence(producer.Get(), fence.Get(), fence.Get(), initial);
        std::puts("PASS: regular vkd3d queue fence baseline.");
        return;
    }

    auto opened = exchange_handle(device.Get(), fence.Get());
    if (mode == FenceRun::timing || mode == FenceRun::timing_1ms) {
        measure_shared_fence_path(device.Get(), producer.Get(), fence.Get(), opened.Get(), initial,
                                  mode == FenceRun::timing_1ms);
        return;
    }
    auto reopened = exchange_handle(device.Get(), opened.Get());
    check(fence->GetCompletedValue() == initial && opened->GetCompletedValue() == initial &&
          reopened->GetCompletedValue() == initial, "re-exported vkd3d fence lost the original payload");
    ComPtr<ID3D12CommandQueue> consumer;
    hr(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&consumer)), "create vkd3d consumer queue");
    check_shared_queues(device.Get(), producer.Get(), consumer.Get(), fence.Get(), opened.Get(), reopened.Get(), initial);
    measure_fence(producer.Get(), fence.Get(), reopened.Get(), initial + 2);
}

} // namespace

static LONG WINAPI print_unhandled_exception(EXCEPTION_POINTERS *exception)
{
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    MEMORY_BASIC_INFORMATION region{};
    wchar_t module[MAX_PATH] = L"(unknown)";
    uintptr_t offset = 0;
    if (VirtualQuery(record->ExceptionAddress, &region, sizeof(region)) == sizeof(region) &&
        region.Type == MEM_IMAGE) {
        GetModuleFileNameW(static_cast<HMODULE>(region.AllocationBase), module, MAX_PATH);
        offset = reinterpret_cast<uintptr_t>(record->ExceptionAddress) -
            reinterpret_cast<uintptr_t>(region.AllocationBase);
    }
    std::fprintf(stderr, "Unhandled exception 0x%08lx in %ls at module offset 0x%llx\n",
                 static_cast<unsigned long>(record->ExceptionCode), module,
                 static_cast<unsigned long long>(offset));
    return EXCEPTION_CONTINUE_SEARCH;
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(print_unhandled_exception);
    try {
        check(argc == 2, "usage: Check-Vkd3dMarker.exe <private vulkan-1.dll>");
        if (!std::wcscmp(argv[1], L"--shared-fence"))
            run_installed_fences(FenceRun::shared);
        else if (!std::wcscmp(argv[1], L"--regular-fence"))
            run_installed_fences(FenceRun::regular);
        else if (!std::wcscmp(argv[1], L"--shared-fence-timing"))
            run_installed_fences(FenceRun::timing);
        else if (!std::wcscmp(argv[1], L"--shared-fence-timing-1ms"))
            run_installed_fences(FenceRun::timing_1ms);
        else
            run(argv[1]);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
