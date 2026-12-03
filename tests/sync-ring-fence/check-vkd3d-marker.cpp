#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;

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

constexpr GUID factory_class{0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};
constexpr GUID factory_iid{0x61f307d3, 0xd34e, 0x4e7c, {0x83, 0x74, 0x3b, 0xa4, 0xde, 0x23, 0xcc, 0xcb}};
constexpr GUID interop_iid{0x39da4e09, 0xbd1c, 0x4198, {0x9f, 0xae, 0x86, 0xbb, 0xe3, 0xbe, 0x41, 0xfd}};
constexpr uint32_t copied_word = 0x91a2bc35;

using GetInterface = HRESULT (WINAPI *)(REFCLSID, REFIID, void **);
using CreateFactory = HRESULT (WINAPI *)(REFIID, void **);
using Marker = LONG (WINAPI *)(VkQueue, HANDLE, uint32_t *, uint32_t *, uint32_t *);

struct Handle {
    HANDLE value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Handle() { check(value != nullptr, "CreateEvent"); }
    ~Handle() { CloseHandle(value); }
};

ComPtr<ID3D12Device> create_device()
{
    auto dxgi = LoadLibraryW(L"dxvk_dxgi.dll");
    auto core = LoadLibraryW(L"vkd3d_d3d12core.dll");
    check(dxgi && core, "load private DXVK and vkd3d");
    ComPtr<IDXGIFactory1> dxgi_factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<DeviceFactory> d3d_factory;
    ComPtr<ID3D12Device> device;
    hr(function<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"), "CreateDXGIFactory1 export")
        (IID_PPV_ARGS(&dxgi_factory)), "CreateDXGIFactory1");
    hr(dxgi_factory->EnumAdapters1(0, &adapter), "EnumAdapters1");
    hr(function<GetInterface>(GetProcAddress(core, "D3D12GetInterface"), "D3D12GetInterface export")
        (factory_class, factory_iid, reinterpret_cast<void **>(d3d_factory.GetAddressOf())), "D3D12GetInterface");
    hr(d3d_factory->CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "CreateDevice");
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

    auto device = create_device();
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

} // namespace

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        check(argc == 2, "usage: Check-Vkd3dMarker.exe <private vulkan-1.dll>");
        run(argv[1]);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
