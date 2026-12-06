#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void check(VkResult result, const char *operation)
{
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + " returned " + std::to_string(result));
}

template <typename T, typename P>
T function(P address, const char *name)
{
    require(address != nullptr, name);
    T result;
    static_assert(sizeof(result) == sizeof(address));
    std::memcpy(&result, &address, sizeof(result));
    return result;
}

template <typename T>
T info(VkStructureType type)
{
    T result{};
    result.sType = type;
    return result;
}

using Marker = LONG (WINAPI *)(VkQueue, HANDLE, uint32_t *, uint32_t *, uint32_t *);
using Gate = LONG (WINAPI *)(VkQueue, VkQueue, HANDLE, LONG *, LONG *);
using SchedulerWait = LONG (WINAPI *)(VkQueue, HANDLE, HANDLE, HANDLE);
using CreateSharedFence = LONG (WINAPI *)(VkQueue, uint32_t *, HANDLE *, const volatile uint64_t **, uint64_t *);
using OpenQueueFence = LONG (WINAPI *)(VkQueue, HANDLE, uint32_t *);
using CloseQueueFence = LONG (WINAPI *)(VkQueue, uint32_t);
using SignalQueueFence = LONG (WINAPI *)(VkQueue, uint32_t, uint64_t);
using WaitImportedFence = NTSTATUS (WINAPI *)(VkQueue, HANDLE, uint64_t, HANDLE, HANDLE, DWORD);
using ImportFenceBridge = NTSTATUS (WINAPI *)(VkQueue, HANDLE, void **);
using QueueFenceBridgeWait = NTSTATUS (WINAPI *)(void *, uint64_t, void **, VkSemaphore *);
using FenceBridgeWaitResult = NTSTATUS (WINAPI *)(void *, DWORD);
using ReleaseFenceBridgeWait = NTSTATUS (WINAPI *)(void *);
using CloseFenceBridge = NTSTATUS (WINAPI *)(void *);
using SignalFenceBridge = NTSTATUS (WINAPI *)(void *, VkQueue, uint64_t);
using WaitSharedFence = LONG (WINAPI *)(VkQueue, uint32_t, uint64_t, HANDLE);
using DirectStats = LONG (WINAPI *)(VkQueue, uint64_t *);
constexpr uint32_t gpu_word = 0x91a2bc35;
constexpr NTSTATUS status_cancelled = static_cast<NTSTATUS>(0xc0000120);
constexpr NTSTATUS status_device_removed = static_cast<NTSTATUS>(0xc00002b6);

#ifdef _WIN64
constexpr const wchar_t *installed_icd = L"vulkan_virtio.dll";
#define VENUS_EXPORT(dll, name, stack_bytes) GetProcAddress(dll, name)
#else
constexpr const wchar_t *installed_icd = L"vulkan_virtio32.dll";
#define VENUS_EXPORT(dll, name, stack_bytes) GetProcAddress(dll, name "@" #stack_bytes)
#endif

struct Event {
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Event() { require(handle != nullptr, "CreateEvent failed"); }
    ~Event() { CloseHandle(handle); }
};

struct SubmitTiming {
    double predecessor_submit_us;
    double successor_submit_us;
    double tail_submit_us;
    double predecessor_release_us;
    double successor_release_us;
};

struct SubmitTimingRun {
    std::vector<SubmitTiming> cold;
    std::vector<SubmitTiming> warm;
    uint64_t warm_cycles = 0;
    unsigned missed_deadlines = 0;
    double warm_seconds = 0;
};

#define INSTANCE(name) function<PFN_##name>(get_instance(instance, #name), #name)
#define DEVICE(name) function<PFN_##name>(get_device(device, #name), #name)

struct Context {
    PFN_vkGetInstanceProcAddr get_instance;
    PFN_vkGetDeviceProcAddr get_device = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceIDProperties adapter_id{};
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkQueue other_queue = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore release = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t device_local_types = 0;
    void *mapped = nullptr;

    explicit Context(PFN_vkGetInstanceProcAddr loader, bool public_import = false,
                     bool require_sync2 = false, bool two_queues = false,
                     VkDeviceSize fill_size = sizeof(uint32_t))
        : get_instance(loader)
    {
        const bool use_sync2 = public_import || require_sync2;
        const uint32_t api_version = use_sync2 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
        const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr,
                                    "Venus ring fence check", 1, nullptr, 0, api_version};
        auto create = info<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        create.pApplicationInfo = &app;
        check(INSTANCE(vkCreateInstance)(&create, nullptr, &instance), "vkCreateInstance");
        get_device = INSTANCE(vkGetDeviceProcAddr);
        auto enumerate = INSTANCE(vkEnumeratePhysicalDevices);
        uint32_t count = 0;
        check(enumerate(instance, &count, nullptr), "vkEnumeratePhysicalDevices count");
        std::vector<VkPhysicalDevice> devices(count);
        check(enumerate(instance, &count, devices.data()), "vkEnumeratePhysicalDevices");
        VkPhysicalDevice selected = VK_NULL_HANDLE;
        for (VkPhysicalDevice candidate : devices) {
            auto id = info<VkPhysicalDeviceDriverProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES);
            auto properties = info<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
            auto adapter = info<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
            id.pNext = &adapter;
            properties.pNext = &id;
            INSTANCE(vkGetPhysicalDeviceProperties2)(candidate, &properties);
            if (id.driverID == VK_DRIVER_ID_MESA_VENUS &&
                properties.properties.apiVersion >= api_version) {
                selected = candidate;
                physical = candidate;
                adapter_id = adapter;
                std::printf("Venus device: %s\n", properties.properties.deviceName);
                break;
            }
        }
        require(selected != VK_NULL_HANDLE, "no Venus device for the requested Vulkan API version");

        auto features = info<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        auto timeline = info<VkPhysicalDeviceTimelineSemaphoreFeatures>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
        auto sync2 = info<VkPhysicalDeviceSynchronization2Features>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES);
        if (use_sync2)
            timeline.pNext = &sync2;
        features.pNext = &timeline;
        INSTANCE(vkGetPhysicalDeviceFeatures2)(selected, &features);
        require(timeline.timelineSemaphore, "timeline semaphores unavailable");

        auto family_properties = INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
        family_properties(selected, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        family_properties(selected, &count, families.data());
        uint32_t family = 0;
        while (family < count && (!families[family].queueCount ||
                                  !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)))
            ++family;
        require(family < count, "no graphics queue");

        const float priorities[] = {1.0f, 1.0f};
        auto queue_info = info<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = priorities;
        VkDeviceQueueCreateInfo queue_infos[] = {queue_info, queue_info};
        uint32_t other_family = family, other_index = 0, queue_info_count = 1;
        if (two_queues) {
            if (families[family].queueCount > 1) {
                queue_infos[0].queueCount = 2;
                other_index = 1;
            } else {
                const VkQueueFlags transfer = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
                for (uint32_t i = 0; i < count; ++i) {
                    if (i != family && families[i].queueCount && (families[i].queueFlags & transfer)) {
                        other_family = i;
                        break;
                    }
                }
                require(other_family != family, "the Venus device does not expose two usable queues");
                queue_infos[1].queueFamilyIndex = other_family;
                queue_info_count = 2;
            }
        }
        auto device_info = info<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        device_info.pNext = &timeline;
        device_info.queueCreateInfoCount = queue_info_count;
        device_info.pQueueCreateInfos = queue_infos;
        const char *external_semaphore = VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME;
        if (use_sync2)
            require(sync2.synchronization2, "synchronization2 unavailable");
        if (public_import) {
            device_info.enabledExtensionCount = 1;
            device_info.ppEnabledExtensionNames = &external_semaphore;
        }
        check(INSTANCE(vkCreateDevice)(selected, &device_info, nullptr, &device), "vkCreateDevice");
        DEVICE(vkGetDeviceQueue)(device, family, 0, &queue);
        if (two_queues) {
            DEVICE(vkGetDeviceQueue)(device, other_family, other_index, &other_queue);
            require(other_queue != VK_NULL_HANDLE && other_queue != queue, "queue selection was not independent");
            std::printf("Queue selection: A family=%u index=0, B family=%u index=%u\n",
                        family, other_family, other_index);
        }

        auto fence_info = info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        check(DEVICE(vkCreateFence)(device, &fence_info, nullptr, &fence), "vkCreateFence");
        release = create_timeline(0);

        auto buffer_info = info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        buffer_info.size = fill_size;
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(DEVICE(vkCreateBuffer)(device, &buffer_info, nullptr, &buffer), "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        DEVICE(vkGetBufferMemoryRequirements)(device, buffer, &requirements);
        VkPhysicalDeviceMemoryProperties memory_properties{};
        INSTANCE(vkGetPhysicalDeviceMemoryProperties)(selected, &memory_properties);
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
            if (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                device_local_types |= 1u << i;
        }
        uint32_t type = 0;
        const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (; type < memory_properties.memoryTypeCount; ++type) {
            if ((requirements.memoryTypeBits & (1u << type)) &&
                (memory_properties.memoryTypes[type].propertyFlags & need) == need)
                break;
        }
        require(type < memory_properties.memoryTypeCount, "no host coherent memory type");
        auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        check(DEVICE(vkAllocateMemory)(device, &allocation, nullptr, &memory), "vkAllocateMemory");
        check(DEVICE(vkBindBufferMemory)(device, buffer, memory, 0), "vkBindBufferMemory");
        check(DEVICE(vkMapMemory)(device, memory, 0, sizeof(uint32_t), 0, &mapped), "vkMapMemory");
        *static_cast<uint32_t *>(mapped) = 0;

        auto pool_info = info<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pool_info.queueFamilyIndex = family;
        check(DEVICE(vkCreateCommandPool)(device, &pool_info, nullptr, &pool), "vkCreateCommandPool");
        auto alloc_commands = info<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        alloc_commands.commandPool = pool;
        alloc_commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc_commands.commandBufferCount = 1;
        check(DEVICE(vkAllocateCommandBuffers)(device, &alloc_commands, &commands), "vkAllocateCommandBuffers");
        auto begin = info<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        check(DEVICE(vkBeginCommandBuffer)(commands, &begin), "vkBeginCommandBuffer");
        DEVICE(vkCmdFillBuffer)(commands, buffer, 0, fill_size, gpu_word);
        auto barrier = info<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        DEVICE(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                      0, 1, &barrier, 0, nullptr, 0, nullptr);
        check(DEVICE(vkEndCommandBuffer)(commands), "vkEndCommandBuffer");
    }

    void submit(bool held, VkSemaphore wait_semaphore = VK_NULL_HANDLE, uint64_t wait_for = 1)
    {
        auto wait_value = info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        wait_value.waitSemaphoreValueCount = 1;
        wait_value.pWaitSemaphoreValues = &wait_for;
        if (wait_semaphore == VK_NULL_HANDLE)
            wait_semaphore = release;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        auto submission = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        if (held) {
            submission.pNext = &wait_value;
            submission.waitSemaphoreCount = 1;
            submission.pWaitSemaphores = &wait_semaphore;
            submission.pWaitDstStageMask = &stage;
        }
        submission.commandBufferCount = 1;
        submission.pCommandBuffers = &commands;
        check(DEVICE(vkQueueSubmit)(queue, 1, &submission, fence), "vkQueueSubmit");
    }

    void submit2_public_wait(VkSemaphore semaphore, uint64_t target)
    {
        auto wait = info<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        wait.semaphore = semaphore;
        wait.value = target;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        auto command_info = info<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        command_info.commandBuffer = commands;
        command_info.deviceMask = 1;
        auto submission = info<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
        submission.waitSemaphoreInfoCount = 1;
        submission.pWaitSemaphoreInfos = &wait;
        submission.commandBufferInfoCount = 1;
        submission.pCommandBufferInfos = &command_info;
        check(DEVICE(vkQueueSubmit2)(queue, 1, &submission, fence), "vkQueueSubmit2");
    }

    void submit_public_signals(VkSemaphore imported, uint64_t gate, uint64_t first, bool submit2)
    {
        const uint64_t last = first + 1;
        if (submit2) {
            VkSemaphoreSubmitInfo wait0 = info<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
            wait0.semaphore = release;
            wait0.value = gate;
            wait0.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            VkSemaphoreSubmitInfo external = wait0;
            external.semaphore = imported;
            external.value = first;
            VkSemaphoreSubmitInfo signal0 = external;
            signal0.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            VkSemaphoreSubmitInfo signal1 = external;
            signal1.value = last;
            auto command = info<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
            command.commandBuffer = commands;
            command.deviceMask = 1;

            VkSubmitInfo2 batches[2] = {
                info<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2),
                info<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2),
            };
            batches[0].waitSemaphoreInfoCount = 1;
            batches[0].pWaitSemaphoreInfos = &wait0;
            batches[0].commandBufferInfoCount = 1;
            batches[0].pCommandBufferInfos = &command;
            batches[0].signalSemaphoreInfoCount = 1;
            batches[0].pSignalSemaphoreInfos = &signal0;
            batches[1].waitSemaphoreInfoCount = 1;
            batches[1].pWaitSemaphoreInfos = &external;
            batches[1].signalSemaphoreInfoCount = 1;
            batches[1].pSignalSemaphoreInfos = &signal1;
            check(DEVICE(vkQueueSubmit2)(queue, 2, batches, fence), "vkQueueSubmit2 imported signals");
        } else {
            VkTimelineSemaphoreSubmitInfo time[2] = {
                info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO),
                info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO),
            };
            time[0].pWaitSemaphoreValues = &gate;
            time[0].pSignalSemaphoreValues = &first;
            time[1].pWaitSemaphoreValues = &first;
            time[1].pSignalSemaphoreValues = &last;
            VkSubmitInfo batches[2] = {
                info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO),
                info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO),
            };
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            for (size_t i = 0; i < 2; ++i) {
                time[i].waitSemaphoreValueCount = 1;
                time[i].signalSemaphoreValueCount = 1;
                batches[i].pNext = &time[i];
                batches[i].waitSemaphoreCount = 1;
                batches[i].pWaitDstStageMask = &stage;
                batches[i].signalSemaphoreCount = 1;
                batches[i].pSignalSemaphores = &imported;
            }
            batches[0].pWaitSemaphores = &release;
            batches[0].commandBufferCount = 1;
            batches[0].pCommandBuffers = &commands;
            batches[1].pWaitSemaphores = &imported;
            check(DEVICE(vkQueueSubmit)(queue, 2, batches, fence), "vkQueueSubmit imported signals");
        }
    }

    VkSemaphore create_timeline(uint64_t initial)
    {
        auto type = info<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type.initialValue = initial;
        auto params = info<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        params.pNext = &type;
        VkSemaphore semaphore = VK_NULL_HANDLE;
        check(DEVICE(vkCreateSemaphore)(device, &params, nullptr, &semaphore), "vkCreateSemaphore");
        return semaphore;
    }

    void reset_submission()
    {
        check(DEVICE(vkResetFences)(device, 1, &fence), "vkResetFences");
        *static_cast<uint32_t *>(mapped) = 0;
    }

    void unblock(uint64_t value = 1)
    {
        auto signal = info<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
        signal.semaphore = release;
        signal.value = value;
        check(DEVICE(vkSignalSemaphore)(device, &signal), "vkSignalSemaphore");
    }

    VkResult fence_status()
    {
        return DEVICE(vkGetFenceStatus)(device, fence);
    }

    VkResult wait_for_gpu(uint64_t timeout_ns, VkFence other = VK_NULL_HANDLE)
    {
        const VkFence fences[] = { fence, other };
        return DEVICE(vkWaitForFences)(device, other ? 2 : 1, fences, VK_TRUE, timeout_ns);
    }

    VkFence create_fence()
    {
        auto create = info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        VkFence created = VK_NULL_HANDLE;
        check(DEVICE(vkCreateFence)(device, &create, nullptr, &created), "create test fence");
        return created;
    }

    void queue_successor(bool submit2, uint64_t successor_value, VkFence successor,
                         VkQueue target = VK_NULL_HANDLE)
    {
        if (target == VK_NULL_HANDLE)
            target = queue;

        if (submit2) {
            auto wait = info<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
            wait.semaphore = release;
            wait.value = successor_value;
            wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            auto batch = info<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
            batch.waitSemaphoreInfoCount = 1;
            batch.pWaitSemaphoreInfos = &wait;
            check(DEVICE(vkQueueSubmit2)(target, 1, &batch, successor), "queue successor with Submit2");
        } else {
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            auto wait = info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            wait.waitSemaphoreValueCount = 1;
            wait.pWaitSemaphoreValues = &successor_value;
            auto batch = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            batch.pNext = &wait;
            batch.waitSemaphoreCount = 1;
            batch.pWaitSemaphores = &release;
            batch.pWaitDstStageMask = &stage;
            check(DEVICE(vkQueueSubmit)(target, 1, &batch, successor), "queue successor with Submit");
        }
    }

    VkFence submit_successor(bool submit2)
    {
        const VkFence successor = create_fence();
        const auto begin = std::chrono::steady_clock::now();
        queue_successor(submit2, 2, successor);
        std::printf("Successor %s returned in %.1f us before the submitting thread released its predecessor.\n",
                    submit2 ? "Submit2" : "Submit",
                    std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count());

        return successor;
    }

    VkFence submit_tail()
    {
        const VkFence tail = create_fence();
        check(DEVICE(vkQueueSubmit)(queue, 0, nullptr, tail), "queue submission behind successor");
        return tail;
    }

    void destroy_fence(VkFence finished)
    {
        DEVICE(vkDestroyFence)(device, finished, nullptr);
    }

    void check_wait_before_signal(bool submit2)
    {
        submit(true);
        VkFence successor = submit_successor(submit2);
        VkFence tail = submit_tail();
        require(wait_for_gpu(2000000) == VK_TIMEOUT, "predecessor signaled before its gate was released");
        unblock();
        confirm();
        require(DEVICE(vkGetFenceStatus)(device, successor) == VK_NOT_READY,
                "successor signaled before the CPU released its gate");
        unblock(2);
        const VkFence pending[] = { successor, tail };
        check(DEVICE(vkWaitForFences)(device, std::size(pending), pending, VK_TRUE, 2000000000),
              "wait for successor and tail after CPU signal");
        destroy_fence(successor);
        destroy_fence(tail);
        std::puts("PASS: same-queue wait-before-signal progressed on the submitting thread.");
    }

    void check_grouped_fence_waits(uint32_t count, bool check_threads)
    {
        using Clock = std::chrono::steady_clock;
        using Microseconds = std::chrono::duration<double, std::micro>;
        constexpr unsigned rounds = 8;
        constexpr uint64_t wait_ns = 2000000000;
        const auto wait = DEVICE(vkWaitForFences);
        const auto status = DEVICE(vkGetFenceStatus);
        const auto reset = DEVICE(vkResetFences);
        std::vector<VkFence> fences(count);
        for (VkFence &item : fences)
            item = create_fence();

        std::array<double, rounds> any_latency{};
        ULONG64 start_cycles = 0, end_cycles = 0;
        require(QueryProcessCycleTime(GetCurrentProcess(), &start_cycles), "read grouped wait start cycles");
        for (unsigned i = 0; i < rounds; ++i) {
            const uint64_t early = 1 + 2 * i;
            const uint64_t late = early + 1;
            for (uint32_t j = 0; j < count; ++j) {
                const bool secondary = j % 2 != 0;
                queue_successor(false, secondary ? early : late, fences[j], secondary ? other_queue : queue);
            }
            require(wait(device, count, fences.data(), VK_FALSE, 1000000) == VK_TIMEOUT,
                    "one of the grouped fences signaled before either queue was released");

            if (!i && check_threads) {
                DWORD before = 0, after = 0;
                require(GetProcessHandleCount(GetCurrentProcess(), &before), "read initial process handle count");
                constexpr unsigned wait_threads = 32;
                for (unsigned j = 0; j < wait_threads; ++j) {
                    VkResult result = VK_NOT_READY;
                    std::jthread waiter([&] {
                        result = wait(device, count, fences.data(), VK_TRUE, 2000000);
                    });
                    waiter.join();
                    require(result == VK_TIMEOUT, "short-lived wait thread did not time out");
                }
                require(GetProcessHandleCount(GetCurrentProcess(), &after), "read final process handle count");
                std::printf("Short-lived wait threads=%u process handles before=%lu after=%lu\n",
                            wait_threads, before, after);
                require(after <= before + 2, "process retained wait timer handles after callers exited");
            }

            Event armed;
            Clock::time_point release_time;
            std::exception_ptr fail;
            std::jthread release_worker([&] {
                try {
                    require(WaitForSingleObject(armed.handle, 1000) == WAIT_OBJECT_0, "timed release was not armed");
                    Sleep(2);
                    release_time = Clock::now();
                    unblock(early);
                } catch (...) {
                    fail = std::current_exception();
                }
            });
            require(SetEvent(armed.handle), "arm secondary queue release");
            const VkResult any = wait(device, count, fences.data(), VK_FALSE, wait_ns);
            const auto done = Clock::now();
            release_worker.join();
            if (fail)
                std::rethrow_exception(fail);
            check(any, "wait-any after independent queue release");
            any_latency[i] = Microseconds(done - release_time).count();
            require(status(device, fences[0]) == VK_NOT_READY,
                    "the first queue completed before its CPU signal");
            require(wait(device, count, fences.data(), VK_TRUE, 100000) == VK_TIMEOUT,
                    "the short wait-all completed before the first queue was released");
            require(wait(device, count, fences.data(), VK_TRUE, 2000000) == VK_TIMEOUT,
                    "wait-all completed before the first queue was released");
            unblock(late);
            check(wait(device, count, fences.data(), VK_TRUE, wait_ns), "wait-all after both queues released");
            check(reset(device, count, fences.data()), "reset grouped fences");
            require(wait(device, count, fences.data(), VK_FALSE, 0) == VK_TIMEOUT,
                    "a grouped fence retained its signal after reset");
        }
        require(QueryProcessCycleTime(GetCurrentProcess(), &end_cycles), "read grouped wait end cycles");
        for (VkFence item : fences)
            destroy_fence(item);
        std::sort(any_latency.begin(), any_latency.end());
        std::printf("Grouped wait-any release to return: fences=%u p50=%.1f max=%.1f us process_cycles=%llu\n",
                    count, (any_latency[rounds / 2 - 1] + any_latency[rounds / 2]) / 2, any_latency.back(),
                    static_cast<unsigned long long>(end_cycles - start_cycles));
        std::printf("PASS: %u fences across two queues passed wait-any, wait-all, timeout and reset.\n", count);
    }

    void check_deferred_wake_boundaries()
    {
        submit(true);
        std::array<VkFence, 6> group{};
        group[0] = create_fence();
        queue_successor(false, 2, group[0]);
        for (size_t i = 1; i < group.size(); ++i)
            group[i] = submit_tail();
        const VkFence gated = create_fence();
        queue_successor(true, 3, gated);

        require(wait_for_gpu(2000000) == VK_TIMEOUT, "predecessor signaled while held");
        unblock();
        confirm();
        unblock(2);
        const auto wait = DEVICE(vkWaitForFences);
        check(wait(device, group.size(), group.data(), VK_TRUE, 2000000000), "wait for ungated tail group");
        require(wait(device, 1, &gated, VK_TRUE, 2000000) == VK_TIMEOUT,
                "gated tail completed without its CPU signal");
        unblock(3);
        check(wait(device, 1, &gated, VK_TRUE, 2000000000), "wait for gated tail after its CPU signal");
        for (const VkFence completed : group)
            destroy_fence(completed);
        destroy_fence(gated);
        std::puts("PASS: all six preceding fences completed while the later wait was held.");
    }

    void time_submit_guard(bool submit2, bool verify, unsigned warm_rounds, HANDLE pacing, SubmitTimingRun &run)
    {
        using Clock = std::chrono::steady_clock;
        using Microseconds = std::chrono::duration<double, std::micro>;
        constexpr auto frame_period = std::chrono::nanoseconds(1000000000 / 120);
        constexpr uint64_t timeout_ns = 2000000000;
        const VkFence successor = create_fence();
        const VkFence tail = create_fence();
        const VkFence pending[] = { successor, tail };
        const VkFence reset[] = { fence, successor, tail };
        const auto queue_submit = DEVICE(vkQueueSubmit);
        const auto status = DEVICE(vkGetFenceStatus);
        const auto wait = DEVICE(vkWaitForFences);
        const auto reset_fences = DEVICE(vkResetFences);
        const auto pause = [&](std::chrono::nanoseconds delay) {
            LARGE_INTEGER due;
            due.QuadPart = -std::max<int64_t>(1, delay.count() / 100);
            require(SetWaitableTimer(pacing, &due, 0, nullptr, nullptr, FALSE), "arm pacing timer");
            require(WaitForSingleObject(pacing, 1000) == WAIT_OBJECT_0, "wait for pacing timer");
        };
        const auto round = [&](uint64_t gate) {
            *static_cast<uint32_t *>(mapped) = 0;
            const auto begin = Clock::now();
            submit(true, VK_NULL_HANDLE, gate);
            const auto after_predecessor = Clock::now();
            queue_successor(submit2, gate + 1, successor);
            const auto after_successor = Clock::now();
            check(queue_submit(queue, 0, nullptr, tail), "queue timing tail");
            const auto after_tail = Clock::now();

            require(status(device, fence) == VK_NOT_READY, "predecessor escaped its hold");
            const auto release_predecessor = Clock::now();
            unblock(gate);
            check(wait_for_gpu(timeout_ns), "wait for timing predecessor");
            const auto predecessor_seen = Clock::now();
            require(status(device, successor) == VK_NOT_READY, "successor escaped its hold");
            if (verify) {
                require(wait(device, 1, &successor, VK_TRUE, 2000000) == VK_TIMEOUT,
                        "finite successor wait completed during its hold");
            }
            const auto release_successor = Clock::now();
            unblock(gate + 1);
            check(wait(device, std::size(pending), pending, VK_TRUE, timeout_ns), "wait for timing successor and tail");
            const auto successor_seen = Clock::now();
            require(readback() == gpu_word, "timed predecessor readback did not match");
            check(reset_fences(device, std::size(reset), reset), "reset timing fences");
            if (verify) {
                require(wait(device, std::size(pending), pending, VK_FALSE, 0) == VK_TIMEOUT,
                        "reset successor or tail retained a signal");
            }
            return SubmitTiming{
                Microseconds(after_predecessor - begin).count(),
                Microseconds(after_successor - after_predecessor).count(),
                Microseconds(after_tail - after_successor).count(),
                Microseconds(predecessor_seen - release_predecessor).count(),
                Microseconds(successor_seen - release_successor).count(),
            };
        };

        run.cold.push_back(round(1));
        pause(frame_period);
        ULONG64 before = 0, after = 0;
        require(QueryProcessCycleTime(GetCurrentProcess(), &before), "query cycles before repeated submits");
        const auto start = Clock::now();
        for (unsigned i = 0; i < warm_rounds; ++i) {
            run.warm.push_back(round(3 + 2 * i));
            const auto deadline = start + (i + 1) * frame_period;
            const auto left = deadline - Clock::now();
            if (left <= Clock::duration::zero()) {
                ++run.missed_deadlines;
                continue;
            }
            pause(std::chrono::duration_cast<std::chrono::nanoseconds>(left));
        }
        run.warm_seconds += std::chrono::duration<double>(Clock::now() - start).count();
        require(QueryProcessCycleTime(GetCurrentProcess(), &after), "query cycles after repeated submits");
        run.warm_cycles += after - before;
        destroy_fence(successor);
        destroy_fence(tail);
    }

    void bench_marker_lateness(ID3D12Fence *shared, uint32_t imported, SignalQueueFence signal)
    {
        using Clock = std::chrono::steady_clock;
        using Microseconds = std::chrono::duration<double, std::micro>;
        constexpr size_t rounds = 32;
        constexpr uint64_t timeout_ns = 1000000000;
        const auto submit = DEVICE(vkQueueSubmit);
        const auto wait = DEVICE(vkWaitForFences);
        const auto status = DEVICE(vkGetFenceStatus);
        const auto reset = DEVICE(vkResetFences);
        const auto create = info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        std::array<VkFence, 16> fences{fence};
        for (size_t i = 1; i < fences.size(); ++i)
            check(DEVICE(vkCreateFence)(device, &create, nullptr, &fences[i]), "create successor fence");

        uint64_t release_value = 0, marker_value = 0;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        for (const uint32_t count : {2u, 3u, 16u}) {
            const bool burst = count == fences.size();
            std::array<std::array<double, rounds>, 2> lateness{}, submission_cost{};
            std::array<unsigned, 2> blocked_at_target{}, blocked_by_last{};
            for (size_t round = 0; round < rounds; ++round) {
                const uint64_t first = release_value + 1;
                Event at_submit, at_wait;
                const HANDLE events[] = {at_submit.handle, at_wait.handle};
                const uint64_t targets[] = {marker_value + 1, marker_value + 2};
                for (size_t i = 0; i < std::size(events); ++i)
                    require(SUCCEEDED(shared->SetEventOnCompletion(targets[i], events[i])),
                            "register WDDM marker event");
                const auto mark = [&](size_t i) {
                    const auto begin = Clock::now();
                    const LONG result = signal(queue, imported, targets[i]);
                    submission_cost[i][round] = Microseconds(Clock::now() - begin).count();
                    if (result)
                        std::fprintf(stderr, "Queue marker status=0x%08lx\n", result);
                    require(result == 0, "enqueue completion marker on Venus queue");
                };
                auto timeline = info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
                timeline.waitSemaphoreValueCount = 1;
                auto batch = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
                batch.pNext = &timeline;
                batch.waitSemaphoreCount = 1;
                batch.pWaitSemaphores = &release;
                batch.pWaitDstStageMask = &stage;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t gate_value = burst ? first : ++release_value;
                    timeline.pWaitSemaphoreValues = &gate_value;
                    check(submit(queue, 1, &batch, fences[i]), "submit held batch");
                    if (i == 0)
                        mark(0);
                }
                if (burst)
                    release_value = first;
                mark(1);
                require(shared->GetCompletedValue() == marker_value &&
                        status(device, fences[0]) == VK_NOT_READY,
                        "completion escaped the initial GPU hold");

                std::array<Clock::time_point, 2> observed;
                std::array<DWORD, 2> wait_result{};
                Event observer_ready;
                std::jthread observer([&] {
                    SetEvent(observer_ready.handle);
                    for (size_t i = 0; i < std::size(events); ++i) {
                        wait_result[i] = WaitForSingleObject(events[i], 2000);
                        observed[i] = Clock::now();
                    }
                });
                require(WaitForSingleObject(observer_ready.handle, 1000) == WAIT_OBJECT_0,
                        "marker observer did not start");
                unblock(first);
                check(wait(device, 1, fences.data(), VK_TRUE, timeout_ns), "wait for target Vulkan fence");
                const auto fence_seen = Clock::now();
                if (!burst) {
                    require(status(device, fences[1]) == VK_NOT_READY, "successor escaped its GPU hold");
                    Sleep(20);
                    const uint64_t while_held = shared->GetCompletedValue();
                    for (size_t i = 0; i < std::size(events); ++i)
                        blocked_at_target[i] += while_held < targets[i];
                }
                if (count == 3) {
                    unblock(first + 1);
                    check(wait(device, 1, &fences[1], VK_TRUE, timeout_ns), "wait for N-1");
                    require(status(device, fences[2]) == VK_NOT_READY, "batch N escaped its GPU hold");
                    Sleep(20);
                    const uint64_t before_last = shared->GetCompletedValue();
                    for (size_t i = 0; i < std::size(events); ++i)
                        blocked_by_last[i] += before_last < targets[i];
                }
                if (!burst)
                    unblock(release_value);
                check(wait(device, count, fences.data(), VK_TRUE, timeout_ns), "wait for all test batches");
                observer.join();
                for (size_t i = 0; i < std::size(events); ++i) {
                    require(wait_result[i] == WAIT_OBJECT_0, "WDDM marker did not complete after release");
                    lateness[i][round] = Microseconds(observed[i] - fence_seen).count();
                }
                marker_value = targets[1];
                require(shared->GetCompletedValue() == marker_value, "WDDM marker value mismatch");
                check(reset(device, count, fences.data()), "reset marker test fences");
            }
            if (burst)
                std::printf("Burst: %zu rounds of %u back-to-back submissions with one release\n", rounds, count);
            else
                std::printf("%s: %zu rounds, 20 ms hold per successor release\n",
                            count == 2 ? "A/B" : "N-2/N-1/N", rounds);
            const auto print = [](const char *name, auto &values) {
                std::sort(values.begin(), values.end());
                std::printf("  %s: p50=%.1f us p90=%.1f us p99=%.1f us\n", name,
                            (values[rounds / 2 - 1] + values[rounds / 2]) / 2,
                            values[(rounds * 90 + 99) / 100 - 1],
                            values[(rounds * 99 + 99) / 100 - 1]);
            };
            for (size_t i = 0; i < lateness.size(); ++i) {
                std::printf("  %s marker\n", i == 0 ? "Submit-time" : "Queue-tail");
                if (!burst)
                    std::printf("  Marker pending with successors held: %u/%zu\n", blocked_at_target[i], rounds);
                if (count == 3)
                    std::printf("  Marker still pending with only N held: %u/%zu\n",
                                blocked_by_last[i], rounds);
                print("WDDM event minus observed Vulkan fence", lateness[i]);
                print("Marker submission API cost", submission_cost[i]);
            }
        }
        for (size_t i = 1; i < fences.size(); ++i)
            DEVICE(vkDestroyFence)(device, fences[i], nullptr);
    }

    void bench_fence_waits(uint32_t count)
    {
        using Clock = std::chrono::steady_clock;
        using Microseconds = std::chrono::duration<double, std::micro>;
        constexpr size_t samples = 24;
        constexpr uint64_t wait_budget = 1000000000;
        auto wait = DEVICE(vkWaitForFences);
        auto status = DEVICE(vkGetFenceStatus);
        auto submit = DEVICE(vkQueueSubmit);
        auto reset = DEVICE(vkResetFences);
        uint64_t gate_value = 0;
        check(DEVICE(vkGetSemaphoreCounterValue)(device, release, &gate_value), "read initial test gate");
        require(gate_value == 0, "test gate must start at zero");
        auto create = info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        std::vector<VkFence> fences(count);
        for (auto &pending : fences)
            check(DEVICE(vkCreateFence)(device, &create, nullptr, &pending), "create test fence");

        std::array<double, samples> any_latency{}, all_latency{}, timeout_wall{};
        std::vector<double> submit_cost;
        submit_cost.reserve(samples * count);
        ULONG64 any_cycles = 0, all_cycles = 0, timeout_cycles = 0;
        ULONG64 process_begin = 0, process_end = 0;
        require(QueryProcessCycleTime(GetCurrentProcess(), &process_begin), "query initial process cycles");
        const auto timed_wait = [&](uint64_t value, VkBool32 wait_all, ULONG64 &cycles) {
            Clock::time_point signal_begin;
            std::exception_ptr signal_error;
            std::thread signaler([&] {
                Sleep(20);
                signal_begin = Clock::now();
                try {
                    unblock(value);
                } catch (...) {
                    signal_error = std::current_exception();
                }
            });
            ULONG64 before = 0, after = 0;
            const BOOL measured_before = QueryThreadCycleTime(GetCurrentThread(), &before);
            const VkResult result = wait(device, count, fences.data(), wait_all, wait_budget);
            const auto finished = Clock::now();
            const BOOL measured_after = QueryThreadCycleTime(GetCurrentThread(), &after);
            signaler.join();
            if (signal_error)
                std::rethrow_exception(signal_error);
            require(measured_before && measured_after, "query waiter CPU cycles");
            cycles += after - before;
            check(result, wait_all ? "wait all test fences" : "wait any test fence");
            require(finished >= signal_begin, "wait returned before the gate was released");
            return Microseconds(finished - signal_begin).count();
        };
        for (size_t round = 0; round < samples; ++round) {
            const uint64_t first = 2 * round + 1, last = first + 1;
            auto timeline = info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            timeline.waitSemaphoreValueCount = 1;
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            auto batch = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            batch.pNext = &timeline;
            batch.waitSemaphoreCount = 1;
            batch.pWaitSemaphores = &release;
            batch.pWaitDstStageMask = &stage;
            for (uint32_t i = 0; i < count; ++i) {
                // Submit the first releasable fence ahead of the late batches, but check it last in wait-any.
                const uint32_t index = (i + count - 1) % count;
                timeline.pWaitSemaphoreValues = i == 0 ? &first : &last;
                const auto submitted = Clock::now();
                const VkResult submit_result = submit(queue, 1, &batch, fences[index]);
                submit_cost.push_back(Microseconds(Clock::now() - submitted).count());
                check(submit_result, "submit held fence");
            }
            require(wait(device, count, fences.data(), VK_FALSE, 0) == VK_TIMEOUT,
                    "wait-any returned before the first release");
            any_latency[round] = timed_wait(first, VK_FALSE, any_cycles);
            check(status(device, fences.back()), "first fence status");
            require(status(device, fences.front()) == VK_NOT_READY, "late fence signaled early");
            ULONG64 before = 0, after = 0;
            require(QueryThreadCycleTime(GetCurrentThread(), &before), "query CPU cycles before timeout");
            const auto begin = Clock::now();
            const VkResult timeout = wait(device, count, fences.data(), VK_TRUE, 10000000);
            timeout_wall[round] = Microseconds(Clock::now() - begin).count();
            require(QueryThreadCycleTime(GetCurrentThread(), &after), "query CPU cycles after timeout");
            timeout_cycles += after - before;
            require(timeout == VK_TIMEOUT, "wait-all did not time out on the late fences");
            all_latency[round] = timed_wait(last, VK_TRUE, all_cycles);
            check(reset(device, count, fences.data()), "reset all test fences");
            require(wait(device, count, fences.data(), VK_FALSE, 0) == VK_TIMEOUT,
                    "reset fences retained a stale signal");
        }
        const auto print = [&](const char *name, auto &times, ULONG64 cycles) {
            std::sort(times.begin(), times.end());
            std::printf("%s: fences=%u samples=%zu median_us=%.1f p95_us=%.1f max_us=%.1f "
                        "waiter_cycles_per_call=%.0f\n", name, count, samples,
                        (times[samples / 2 - 1] + times[samples / 2]) / 2,
                        times[(samples * 95 + 99) / 100 - 1], times.back(),
                        static_cast<double>(cycles) / samples);
        };
        print("First release to wait-any return", any_latency, any_cycles);
        print("Final release to wait-all return", all_latency, all_cycles);
        print("Wait-all 10 ms timeout", timeout_wall, timeout_cycles);
        require(QueryProcessCycleTime(GetCurrentProcess(), &process_end), "query final process cycles");
        std::sort(submit_cost.begin(), submit_cost.end());
        const auto percentile = [&](size_t p) {
            return submit_cost[(submit_cost.size() * p + 99) / 100 - 1];
        };
        std::printf("vkQueueSubmit cost: p50=%.1f us p90=%.1f us p99=%.1f us samples=%zu\n",
                    percentile(50), percentile(90), percentile(99), submit_cost.size());
        std::printf("Guest process cycles for the gated workload: %llu\n",
                    static_cast<unsigned long long>(process_end - process_begin));
        for (VkFence pending : fences)
            DEVICE(vkDestroyFence)(device, pending, nullptr);
        std::printf("PASS: %u fences held, timed out, released and reset across %zu rounds.\n", count, samples);
    }

    void bench_allocations()
    {
        using Clock = std::chrono::steady_clock;
        using Microseconds = std::chrono::duration<double, std::micro>;
        constexpr size_t batch_size = 64;
        constexpr size_t measured_batches = 8;
        auto create_buffer = DEVICE(vkCreateBuffer);
        auto destroy_buffer = DEVICE(vkDestroyBuffer);
        auto allocate = DEVICE(vkAllocateMemory);
        auto free_memory = DEVICE(vkFreeMemory);
        auto bind = DEVICE(vkBindBufferMemory2);
        auto idle = DEVICE(vkQueueWaitIdle);

        std::array<VkBindBufferMemoryInfo, batch_size> bindings{};
        auto buffer_info = info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        buffer_info.size = 256 * 1024;
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        for (auto &binding : bindings) {
            binding.sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO;
            check(create_buffer(device, &buffer_info, nullptr, &binding.buffer), "benchmark vkCreateBuffer");
        }

        VkMemoryRequirements requirements{};
        DEVICE(vkGetBufferMemoryRequirements)(device, bindings.front().buffer, &requirements);
        const uint32_t types = requirements.memoryTypeBits & device_local_types;
        require(types != 0, "no device-local memory type for the benchmark buffer");
        auto allocation = info<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = requirements.size;
        while (!(types & (1u << allocation.memoryTypeIndex)))
            ++allocation.memoryTypeIndex;
        std::printf("Private device-local memory: %llu bytes per allocation, type %u, %zu per batch\n",
                    static_cast<unsigned long long>(allocation.allocationSize), allocation.memoryTypeIndex, batch_size);

        std::vector<double> calls;
        std::array<double, measured_batches> batch_call{}, batch_ready{};
        calls.reserve(batch_size * measured_batches);
        for (size_t round = 0; round <= measured_batches; ++round) {
            if (round != 0) {
                for (auto &binding : bindings)
                    check(create_buffer(device, &buffer_info, nullptr, &binding.buffer), "benchmark vkCreateBuffer");
            }
            check(idle(queue), "benchmark pre-batch vkQueueWaitIdle");

            Clock::time_point begin = Clock::now();
            for (auto &binding : bindings) {
                const auto call_begin = Clock::now();
                check(allocate(device, &allocation, nullptr, &binding.memory), "benchmark vkAllocateMemory");
                const auto call_end = Clock::now();
                if (round != 0)
                    calls.push_back(Microseconds(call_end - call_begin).count());
            }
            const auto submitted = Clock::now();
            check(bind(device, static_cast<uint32_t>(bindings.size()), bindings.data()), "benchmark vkBindBufferMemory2");
            check(idle(queue), "benchmark post-bind vkQueueWaitIdle");
            const auto finished = Clock::now();
            if (round != 0) {
                batch_call[round - 1] = Microseconds(submitted - begin).count();
                batch_ready[round - 1] = Microseconds(finished - begin).count();
            }

            for (const auto &binding : bindings) {
                destroy_buffer(device, binding.buffer, nullptr);
                free_memory(device, binding.memory, nullptr);
            }
        }
        check(idle(queue), "benchmark final vkQueueWaitIdle");
        std::sort(calls.begin(), calls.end());
        std::sort(batch_call.begin(), batch_call.end());
        std::sort(batch_ready.begin(), batch_ready.end());
        const auto median = [](const auto &samples) {
            const size_t half = samples.size() / 2;
            return (samples[half - 1] + samples[half]) / 2;
        };
        std::printf("Allocation call: samples=%zu median_us=%.2f p95_us=%.2f\n",
                    calls.size(), median(calls), calls[(calls.size() * 95 + 99) / 100 - 1]);
        std::printf("Batch median: calls_ms=%.3f bound_and_drained_ms=%.3f\n",
                    median(batch_call) / 1000.0, median(batch_ready) / 1000.0);
        std::puts("PASS: all allocation and bind batches drained.");
    }

    VkExternalSemaphoreFeatureFlags report_external_semaphore_support()
    {
        auto type = info<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        auto query = info<VkPhysicalDeviceExternalSemaphoreInfo>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
        query.pNext = &type;
        query.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        auto properties = info<VkExternalSemaphoreProperties>(VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
        INSTANCE(vkGetPhysicalDeviceExternalSemaphoreProperties)(physical, &query, &properties);
        const bool importable = (properties.externalSemaphoreFeatures &
                                 VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0;
        std::printf("Public Vulkan D3D12 fence timeline import: %s (features=0x%x, compatible=0x%x)\n",
                    importable ? "advertised" : "unavailable",
                    properties.externalSemaphoreFeatures, properties.compatibleHandleTypes);
        return properties.externalSemaphoreFeatures;
    }

    uint32_t readback() const
    {
        return *static_cast<const volatile uint32_t *>(mapped);
    }

    void confirm()
    {
        check(wait_for_gpu(5000000000ULL), "vkWaitForFences");
        require(readback() == gpu_word, "GPU fill value did not arrive");
    }

    void close()
    {
        DEVICE(vkDestroyCommandPool)(device, pool, nullptr);
        DEVICE(vkDestroySemaphore)(device, release, nullptr);
        DEVICE(vkDestroyFence)(device, fence, nullptr);
        DEVICE(vkUnmapMemory)(device, memory);
        DEVICE(vkDestroyBuffer)(device, buffer, nullptr);
        DEVICE(vkFreeMemory)(device, memory, nullptr);
        DEVICE(vkDestroyDevice)(device, nullptr);
        INSTANCE(vkDestroyInstance)(instance, nullptr);
    }
};
#undef INSTANCE
#undef DEVICE

LONG arm(Marker marker, Context &context, const Event &event, const char *label)
{
    uint32_t ring = 0, sequence = 0, pending = 0;
    const LONG status = marker(context.queue, event.handle, &ring, &sequence, &pending);
    std::printf("%s marker ring=%u seqno=%u decode_pending=%u status=0x%08lx\n",
                label, ring, sequence, pending, static_cast<unsigned long>(status));
    return status;
}

void check_hr(HRESULT result, const char *operation)
{
    std::printf("%s: 0x%08lx\n", operation, static_cast<unsigned long>(result));
    require(SUCCEEDED(result), operation);
}

ComPtr<ID3D12Resource> d3d12_buffer(ID3D12Device *device, D3D12_HEAP_TYPE type,
                                   D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(uint32_t);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> resource;
    check_hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                             IID_PPV_ARGS(&resource)), "CreateCommittedResource");
    return resource;
}

void print_nt_status(const char *stage, NTSTATUS status)
{
    std::printf("%s: 0x%08lx\n", stage, static_cast<unsigned long>(status));
}

void report_nt_handle_type(HANDLE handle)
{
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!GetProcAddress(ntdll, "NtQueryObject"))
        return;

    const auto query = function<decltype(&NtQueryObject)>(
        GetProcAddress(ntdll, "NtQueryObject"), "NtQueryObject");
    alignas(PUBLIC_OBJECT_TYPE_INFORMATION) std::array<std::byte, 1024> buffer{};
    const NTSTATUS status = query(handle, ObjectTypeInformation, buffer.data(),
                                 static_cast<ULONG>(buffer.size()), nullptr);
    if (status == 0) {
        const auto &type = reinterpret_cast<const PUBLIC_OBJECT_TYPE_INFORMATION *>(buffer.data())->TypeName;
        std::printf("D3D12 NT handle object type: %.*ls\n", int(type.Length / sizeof(wchar_t)), type.Buffer);
    } else {
        print_nt_status("Query D3D12 NT handle type", status);
    }
}

void diagnose_fence_open(LUID luid, HANDLE nt, VkQueue queue, OpenQueueFence open, CloseQueueFence close)
{
    report_nt_handle_type(nt);
    const auto gdi = GetModuleHandleW(L"gdi32.dll");
    const auto open_adapter = function<PFND3DKMT_OPENADAPTERFROMLUID>(
        GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"), "D3DKMTOpenAdapterFromLuid");
    const auto create_device = function<PFND3DKMT_CREATEDEVICE>(
        GetProcAddress(gdi, "D3DKMTCreateDevice"), "D3DKMTCreateDevice");
    const auto destroy_device = function<PFND3DKMT_DESTROYDEVICE>(
        GetProcAddress(gdi, "D3DKMTDestroyDevice"), "D3DKMTDestroyDevice");
    const auto close_adapter = function<PFND3DKMT_CLOSEADAPTER>(
        GetProcAddress(gdi, "D3DKMTCloseAdapter"), "D3DKMTCloseAdapter");
    const auto open_sync = function<PFND3DKMT_OPENSYNCOBJECTFROMNTHANDLE2>(
        GetProcAddress(gdi, "D3DKMTOpenSyncObjectFromNtHandle2"), "D3DKMTOpenSyncObjectFromNtHandle2");
    const auto create_sync = function<PFND3DKMT_CREATESYNCHRONIZATIONOBJECT2>(
        GetProcAddress(gdi, "D3DKMTCreateSynchronizationObject2"), "D3DKMTCreateSynchronizationObject2");
    const auto destroy_sync = function<PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT>(
        GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject"), "D3DKMTDestroySynchronizationObject");
    const auto share_sync = function<PFND3DKMT_SHAREOBJECTS>(
        GetProcAddress(gdi, "D3DKMTShareObjects"), "D3DKMTShareObjects");

    D3DKMT_OPENADAPTERFROMLUID adapter{};
    adapter.AdapterLuid = luid;
    NTSTATUS status = open_adapter(&adapter);
    print_nt_status("Open diagnostic WDDM adapter", status);
    if (status != 0)
        return;
    D3DKMT_CREATEDEVICE device{};
    device.hAdapter = adapter.hAdapter;
    status = create_device(&device);
    print_nt_status("Create diagnostic WDDM device", status);
    if (status == 0) {
        const auto try_open = [&](const char *label, bool no_wait, bool no_gpu_access, UINT affinity) {
            D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 request{};
            request.hNtHandle = nt;
            request.hDevice = device.hDevice;
            request.Flags.NoWait = no_wait;
            request.Flags.NoGPUAccess = no_gpu_access;
            request.MonitoredFence.EngineAffinity = affinity;
            const NTSTATUS result = open_sync(&request);
            print_nt_status(label, result);
            if (result == 0) {
                D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{request.hSyncObject};
                print_nt_status("Close diagnostic opened fence", destroy_sync(&destroy));
            }
        };
        try_open("D3D12 handle, WDDM producer flags", true, false, 1);
        try_open("D3D12 handle, WDDM default flags", false, false, 0);
        try_open("D3D12 handle, WDDM packet-only flags", false, true, 0);

        D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create{};
        create.hDevice = device.hDevice;
        create.Info.Type = D3DDDI_MONITORED_FENCE;
        create.Info.Flags.Shared = 1;
        create.Info.Flags.NtSecuritySharing = 1;
        status = create_sync(&create);
        print_nt_status("Create control WDDM monitored fence", status);
        if (status == 0) {
            OBJECT_ATTRIBUTES attributes{};
            attributes.Length = sizeof(attributes);
            HANDLE handle = nullptr;
            status = share_sync(1, &create.hSyncObject, &attributes,
                                STANDARD_RIGHTS_READ | D3DDDI_SYNC_OBJECT_SIGNAL, &handle);
            print_nt_status("Share control WDDM monitored fence", status);
            if (status == 0) {
                uint32_t imported = 0;
                print_nt_status("Open control fence through Venus", open(queue, handle, &imported));
                if (imported)
                    print_nt_status("Close control fence through Venus", close(queue, imported));
                CloseHandle(handle);
            }
            D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{create.hSyncObject};
            print_nt_status("Destroy control WDDM fence", destroy_sync(&destroy));
        }

        D3DKMT_DESTROYDEVICE destroy{device.hDevice};
        print_nt_status("Destroy diagnostic WDDM device", destroy_device(&destroy));
    }
    D3DKMT_CLOSEADAPTER close_request{adapter.hAdapter};
    print_nt_status("Close diagnostic WDDM adapter", close_adapter(&close_request));
}

WaitImportedFence imported_wait(HMODULE dll)
{
    return function<WaitImportedFence>(VENUS_EXPORT(dll, "vgpuVenusWaitSharedFence", 28),
                                       "Venus shared fence wait");
}

struct OwnedHandle {
    explicit OwnedHandle(HANDLE handle = nullptr) : value(handle) {}
    OwnedHandle(const OwnedHandle &) = delete;
    OwnedHandle &operator=(const OwnedHandle &) = delete;
    ~OwnedHandle() { if (value) CloseHandle(value); }
    HANDLE value;
};

struct FenceBridgeWait {
    FenceBridgeWaitResult get_result;
    ReleaseFenceBridgeWait release_wait;
    void *object = nullptr;
    VkSemaphore semaphore = VK_NULL_HANDLE;

    NTSTATUS result(DWORD timeout_ms) const
    {
        const NTSTATUS status = get_result(object, timeout_ms);
        print_nt_status("Venus bridge wait result", status);
        return status;
    }

    void release()
    {
        const NTSTATUS status = release_wait(object);
        print_nt_status("Release Venus bridge wait", status);
        require(status == 0, "the Venus bridge could not release the wait");
        object = nullptr;
    }
};

struct FenceBridge {
    const QueueFenceBridgeWait queue_wait;
    const FenceBridgeWaitResult wait_result;
    const ReleaseFenceBridgeWait release_wait;
    const CloseFenceBridge close_bridge;
    const SignalFenceBridge queue_signal;
    void *object = nullptr;

    FenceBridge(HMODULE dll, VkQueue queue, HANDLE shared)
        : queue_wait(function<QueueFenceBridgeWait>(
              VENUS_EXPORT(dll, "vgpuVenusQueueFenceBridgeWait", 20), "queue fence bridge wait")),
          wait_result(function<FenceBridgeWaitResult>(
              VENUS_EXPORT(dll, "vgpuVenusGetFenceBridgeWaitResult", 8), "get fence bridge result")),
          release_wait(function<ReleaseFenceBridgeWait>(
              VENUS_EXPORT(dll, "vgpuVenusReleaseFenceBridgeWait", 4), "release fence bridge wait")),
          close_bridge(function<CloseFenceBridge>(
              VENUS_EXPORT(dll, "vgpuVenusCloseFenceBridge", 4), "close fence bridge")),
          queue_signal(function<SignalFenceBridge>(
              VENUS_EXPORT(dll, "vgpuVenusSignalFenceBridge", 16), "signal fence bridge"))
    {
        const auto import = function<ImportFenceBridge>(
            VENUS_EXPORT(dll, "vgpuVenusImportFenceBridge", 12), "import fence bridge");
        const NTSTATUS status = import(queue, shared, &object);
        print_nt_status("Import Venus fence bridge", status);
        require(status == 0 && object, "the Venus fence bridge could not open the NT fence");
    }

    FenceBridgeWait start(uint64_t target) const
    {
        FenceBridgeWait job{wait_result, release_wait};
        const NTSTATUS status = queue_wait(object, target, &job.object, &job.semaphore);
        print_nt_status("Queue Venus bridge wait", status);
        require(status == 0 && job.object && job.semaphore, "the Venus fence bridge could not register a wait");
        return job;
    }

    NTSTATUS signal(VkQueue queue, uint64_t value) const
    {
        return queue_signal(object, queue, value);
    }

    void close()
    {
        const NTSTATUS status = close_bridge(object);
        object = nullptr;
        print_nt_status("Close Venus fence bridge", status);
        require(status == 0, "the Venus fence bridge could not close the imported fence");
    }
};

void d3d12_to_vulkan_check(HMODULE dll, Context &dependent, ID3D12Device *device,
                           ID3D12CommandQueue *queue, ID3D12Fence *shared)
{
    const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20), "Venus ring marker");
    Context independent(dependent.get_instance);
    ComPtr<ID3D12Fence> gate;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "Create D3D12 producer gate");

    HANDLE nt = nullptr;
    check_hr(device->CreateSharedHandle(shared, nullptr, GENERIC_ALL, nullptr, &nt),
             "Export producer D3D12 fence");
    OwnedHandle handle(nt);
    FenceBridge bridge(dll, dependent.queue, handle.value);
    CloseHandle(handle.value);
    handle.value = nullptr;

    constexpr uint64_t first_target = 0x100000001ULL;
    auto high = bridge.start(first_target + 1);
    auto low = bridge.start(first_target);
    std::printf("Registered higher target %llu before lower target %llu\n",
                static_cast<unsigned long long>(first_target + 1),
                static_cast<unsigned long long>(first_target));
    std::array<FenceBridgeWait *, 2> waits{&low, &high};
    uint64_t previous = 0;
    for (size_t index = 0; index < waits.size(); ++index) {
        auto &job = *waits[index];
        const uint64_t target = first_target + index;
        const uint64_t gate_value = index + 1;
        Event dependent_done, independent_done;
        check_hr(queue->Wait(gate.Get(), gate_value), "Hold the D3D12 producer queue");
        check_hr(queue->Signal(shared, target), "Queue D3D12 producer signal");
        dependent.submit(true, job.semaphore);
        const LONG held_status = arm(marker, dependent, dependent_done, "Dependent Vulkan wake");
        independent.submit(false);
        const LONG independent_status = arm(marker, independent, independent_done, "Independent Vulkan marker");
        const DWORD independent_before = independent_status == 0
            ? WaitForSingleObject(independent_done.handle, 250) : WAIT_FAILED;
        const DWORD dependent_before = WaitForSingleObject(dependent_done.handle, 0);
        const NTSTATUS bridge_before = job.result(0);
        const uint64_t value_before = shared->GetCompletedValue();
        std::printf("Held: previous=%llu target=%llu D3D12 value=%llu dependent=%lu independent=%lu\n",
                    static_cast<unsigned long long>(previous), static_cast<unsigned long long>(target),
                    static_cast<unsigned long long>(value_before), dependent_before, independent_before);

        check_hr(gate->Signal(gate_value), "Release the D3D12 producer queue");
        const NTSTATUS confirmed = job.result(3000);
        const uint64_t value_after = shared->GetCompletedValue();
        const DWORD dependent_after = WaitForSingleObject(dependent_done.handle, 3000);
        std::printf("Released: D3D12 value=%llu dependent=%lu\n",
                    static_cast<unsigned long long>(value_after), dependent_after);

        require(held_status == 0 && independent_status == 0, "could not send a Venus marker");
        require(bridge_before == STATUS_TIMEOUT && value_before == previous, "D3D12 producer escaped its gate");
        require(dependent_before == WAIT_TIMEOUT, "a ring wake bypassed the dependent timeline wait");
        require(independent_before == WAIT_OBJECT_0, "independent Vulkan work did not finish during the hold");
        require(confirmed == 0 && value_after == target, "the Venus bridge did not observe the producer fence");
        require(dependent_after == WAIT_OBJECT_0, "the bridge did not wake dependent Vulkan work");
        dependent.confirm();
        independent.confirm();
        job.release();
        if (index == 0) {
            require(high.result(0) == STATUS_TIMEOUT, "the lower fence released the higher target");
            std::puts("Higher target stayed pending after lower target completed.");
            dependent.reset_submission();
            independent.reset_submission();
        }
        previous = target;
    }
    auto complete = bridge.start(previous);
    require(complete.result(1000) == 0, "the Venus bridge did not recognize a completed fence");
    complete.release();
    const auto pending_high = bridge.start(previous + 2);
    const auto pending_low = bridge.start(previous + 1);
    require(pending_high.result(0) == STATUS_TIMEOUT && pending_low.result(0) == STATUS_TIMEOUT,
            "a pending bridge wait completed early");
    bridge.close();
    check_hr(shared->Signal(previous + 1), "Signal the D3D12 fence after bridge destruction");

    independent.close();
    dependent.close();
    std::puts("PASS: one Venus import released overlapping Vulkan waits independently and closed with pending targets.");
}

VkSemaphore import_public_fence(Context &context, ID3D12Device *device, ID3D12Fence *shared)
{
    const auto import = function<PFN_vkImportSemaphoreWin32HandleKHR>(
        context.get_device(context.device, "vkImportSemaphoreWin32HandleKHR"), "vkImportSemaphoreWin32HandleKHR");
    require(context.report_external_semaphore_support(), "experimental D3D12 timeline import unavailable");
    const VkSemaphore semaphore = context.create_timeline(7);
    HANDLE nt = nullptr;
    check_hr(device->CreateSharedHandle(shared, nullptr, GENERIC_ALL, nullptr, &nt),
             "Export D3D12 fence for Vulkan import");
    OwnedHandle exported(nt);
    auto import_info = info<VkImportSemaphoreWin32HandleInfoKHR>(
        VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR);
    import_info.semaphore = semaphore;
    import_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    import_info.handle = exported.value;
    check(import(context.device, &import_info), "vkImportSemaphoreWin32HandleKHR");
    return semaphore;
}

void public_fence_import_check(HMODULE dll, Context &dependent, ID3D12Device *device,
                               ID3D12CommandQueue *queue, ID3D12Fence *shared)
{
    const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20), "Venus ring marker");
    const auto counter = function<PFN_vkGetSemaphoreCounterValue>(
        dependent.get_device(dependent.device, "vkGetSemaphoreCounterValue"), "vkGetSemaphoreCounterValue");
    const auto wait = function<PFN_vkWaitSemaphores>(
        dependent.get_device(dependent.device, "vkWaitSemaphores"), "vkWaitSemaphores");
    const auto signal = function<PFN_vkSignalSemaphore>(
        dependent.get_device(dependent.device, "vkSignalSemaphore"), "vkSignalSemaphore");
    const auto destroy = function<PFN_vkDestroySemaphore>(
        dependent.get_device(dependent.device, "vkDestroySemaphore"), "vkDestroySemaphore");
    constexpr uint64_t start = 0x100000000ULL;
    check_hr(shared->Signal(start), "Initialize external fence above 32 bits");
    const VkSemaphore semaphore = import_public_fence(dependent, device, shared);
    ComPtr<ID3D12Fence> gate;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "Create Vulkan import producer gate");
    const VkSemaphore local = dependent.create_timeline(2);
    const VkSemaphore semaphores[] = {local, semaphore};
    auto wait_info = info<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    wait_info.semaphoreCount = 2;
    wait_info.pSemaphores = semaphores;

    uint64_t observed = 0;
    for (uint64_t turn = 1; turn <= 2; ++turn) {
        const uint64_t target = start + turn;
        check(counter(dependent.device, semaphore, &observed), "query imported fence before release");
        require(observed == target - 1, "Vulkan did not read the current D3D12 value");
        check_hr(queue->Wait(gate.Get(), turn), "Hold external producer");
        check_hr(queue->Signal(shared, target), "Queue external producer signal");
        if (turn == 1)
            dependent.submit(true, semaphore, target);
        else
            dependent.submit2_public_wait(semaphore, target);

        Event done;
        const LONG armed = arm(marker, dependent, done, "Wake public Vulkan submission");
        const uint64_t values[] = {2, target};
        wait_info.pValues = values;
        const VkResult held = wait(dependent.device, &wait_info, 1000000);
        const DWORD gpu_held = WaitForSingleObject(done.handle, 0);
        check_hr(gate->Signal(turn), "Release external producer");
        check(wait(dependent.device, &wait_info, 3000000000ULL), "Wait on local and imported timelines");
        require(armed == 0 && held == VK_TIMEOUT && gpu_held == WAIT_TIMEOUT, "imported wait completed early");
        require(WaitForSingleObject(done.handle, 3000) == WAIT_OBJECT_0, "public queue wait did not finish");
        dependent.confirm();
        check(counter(dependent.device, semaphore, &observed), "query imported fence after release");
        require(observed == target, "Vulkan counter did not match D3D12");
        std::printf("PASS: %s released imported value %llu.\n", turn == 1 ? "vkQueueSubmit" : "vkQueueSubmit2",
                    static_cast<unsigned long long>(observed));
        if (turn == 1)
            dependent.reset_submission();
    }

    Event signaled;
    constexpr uint64_t host_target = start + 3;
    check_hr(shared->SetEventOnCompletion(host_target, signaled.handle), "Register D3D12 host-signal observer");
    auto signal_info = info<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
    signal_info.semaphore = semaphore;
    signal_info.value = host_target;
    check(signal(dependent.device, &signal_info), "vkSignalSemaphore on the imported fence");
    require(WaitForSingleObject(signaled.handle, 1000) == WAIT_OBJECT_0 &&
            shared->GetCompletedValue() == host_target, "D3D12 did not observe the Vulkan CPU signal");
    std::puts("PASS: D3D12 observed vkSignalSemaphore on the imported payload.");

    ComPtr<ID3D12Fence> gpu_done;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu_done)),
             "Create D3D12 completion fence");
    for (uint64_t turn = 1; turn <= 2; ++turn) {
        dependent.reset_submission();
        const uint64_t first = host_target + turn * 2 - 1;
        const uint64_t last = first + 1;
        Event done;
        check_hr(gpu_done->SetEventOnCompletion(turn, done.handle), "Register D3D12 queue completion");
        check_hr(queue->Wait(shared, last), "Queue D3D12 wait on the Vulkan signal");
        check_hr(queue->Signal(gpu_done.Get(), turn), "Queue D3D12 signal after the imported wait");
        const bool submit2 = turn == 2;
        dependent.submit_public_signals(semaphore, turn, first, submit2);
        const VkResult before = dependent.wait_for_gpu(5000000ULL);
        const DWORD before_d3d12 = WaitForSingleObject(done.handle, 0);
        const uint64_t before_value = shared->GetCompletedValue();

        dependent.unblock(turn);
        dependent.confirm();
        const uint64_t fence_value = shared->GetCompletedValue();
        const DWORD after_d3d12 = WaitForSingleObject(done.handle, 3000);
        std::printf("GPU signal %s: held Vulkan=%d D3D12=%lu shared=%llu, Vulkan fence observed value=%llu D3D12=%lu\n",
                    submit2 ? "vkQueueSubmit2" : "vkQueueSubmit", before, before_d3d12,
                    static_cast<unsigned long long>(before_value),
                    static_cast<unsigned long long>(fence_value), after_d3d12);
        require(before == VK_TIMEOUT && before_d3d12 == WAIT_TIMEOUT && before_value == first - 1,
                "a shared fence signal escaped the Vulkan GPU gate");
        require(fence_value == last && after_d3d12 == WAIT_OBJECT_0,
                "Vulkan completion or D3D12 queue escaped fence publication");
    }
    std::puts("PASS: both Vulkan queue APIs published GPU signals across dependent batches.");
    destroy(dependent.device, semaphore, nullptr);
    destroy(dependent.device, local, nullptr);
    dependent.close();
}

void public_fence_restart_check(HMODULE dll, Context &dependent, ID3D12Device *device,
                                ID3D12Fence *shared, const wchar_t *ready_name)
{
    OwnedHandle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name));
    require(ready.value != nullptr, "could not open the restart readiness event");
    const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20), "Venus ring marker");
    const auto destroy = function<PFN_vkDestroySemaphore>(
        dependent.get_device(dependent.device, "vkDestroySemaphore"), "vkDestroySemaphore");
    const VkSemaphore semaphore = import_public_fence(dependent, device, shared);
    dependent.submit_public_signals(semaphore, 1, 1, true);
    Event pending;
    require(arm(marker, dependent, pending, "Wake held public Vulkan work") == 0,
            "could not wake the held Vulkan submission");
    require(dependent.wait_for_gpu(20000000) == VK_TIMEOUT && shared->GetCompletedValue() == 0,
            "public Vulkan signal escaped the gate before restart");
    require(SetEvent(ready.value), "could not report restart readiness");
    const VkResult gpu = dependent.wait_for_gpu(50000000000ULL);
    const uint64_t value = shared->GetCompletedValue();
    std::printf("After restart: public Vulkan fence=%d shared fence=%llu\n",
                gpu, static_cast<unsigned long long>(value));
    require(gpu == VK_ERROR_DEVICE_LOST && FAILED(device->GetDeviceRemovedReason()),
            "the active public Vulkan wait did not report removal");
    require(value == 0 || value == UINT64_MAX, "a held public Vulkan signal published during removal");
    destroy(dependent.device, semaphore, nullptr);
    dependent.close();
    std::puts("PASS: pending public GPU signals retired on device loss without publication.");
}

void probe_d3d12_fence_open(ID3D12Device *device, ID3D12Fence *reference)
{
    HANDLE exported = nullptr;
    if (SUCCEEDED(device->CreateSharedHandle(reference, nullptr, GENERIC_ALL, nullptr, &exported))) {
        OwnedHandle handle(exported);
        ComPtr<ID3D12Fence> opened;
        print_nt_status("D3D12 OpenSharedHandle for native control",
                        device->OpenSharedHandle(handle.value, IID_PPV_ARGS(&opened)));
    }

    const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    const auto open_adapter = function<PFND3DKMT_OPENADAPTERFROMLUID>(
        GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"), "D3DKMTOpenAdapterFromLuid");
    const auto close_adapter = function<PFND3DKMT_CLOSEADAPTER>(
        GetProcAddress(gdi, "D3DKMTCloseAdapter"), "D3DKMTCloseAdapter");
    const auto create_device = function<PFND3DKMT_CREATEDEVICE>(
        GetProcAddress(gdi, "D3DKMTCreateDevice"), "D3DKMTCreateDevice");
    const auto destroy_device = function<PFND3DKMT_DESTROYDEVICE>(
        GetProcAddress(gdi, "D3DKMTDestroyDevice"), "D3DKMTDestroyDevice");
    const auto create_sync = function<PFND3DKMT_CREATESYNCHRONIZATIONOBJECT2>(
        GetProcAddress(gdi, "D3DKMTCreateSynchronizationObject2"), "D3DKMTCreateSynchronizationObject2");
    const auto destroy_sync = function<PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT>(
        GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject"), "D3DKMTDestroySynchronizationObject");
    const auto share = function<PFND3DKMT_SHAREOBJECTS>(
        GetProcAddress(gdi, "D3DKMTShareObjects"), "D3DKMTShareObjects");

    D3DKMT_OPENADAPTERFROMLUID adapter{};
    adapter.AdapterLuid = device->GetAdapterLuid();
    NTSTATUS status = open_adapter(&adapter);
    print_nt_status("Open WDDM export control adapter", status);
    if (status != 0)
        return;
    D3DKMT_CREATEDEVICE owner{};
    owner.hAdapter = adapter.hAdapter;
    status = create_device(&owner);
    print_nt_status("Create WDDM export control device", status);
    if (status == 0) {
        for (const bool packet : {true, false}) {
            D3DKMT_CREATESYNCHRONIZATIONOBJECT2 sync{};
            sync.hDevice = owner.hDevice;
            sync.Info.Type = D3DDDI_MONITORED_FENCE;
            sync.Info.Flags.Shared = 1;
            sync.Info.Flags.NtSecuritySharing = 1;
            sync.Info.Flags.NoGPUAccess = packet;
            sync.Info.MonitoredFence.InitialFenceValue = 11;
            std::printf("WDDM export control NoGPUAccess=%d\n", packet);
            status = create_sync(&sync);
            print_nt_status("Create WDDM export control fence", status);
            if (status != 0)
                continue;
            OBJECT_ATTRIBUTES attributes{};
            attributes.Length = sizeof(attributes);
            HANDLE nt = nullptr;
            status = share(1, &sync.hSyncObject, &attributes, D3DDDI_SYNC_OBJECT_ALL_ACCESS, &nt);
            print_nt_status("Share WDDM export control fence", status);
            if (status == 0 && nt) {
                OwnedHandle handle(nt);
                ComPtr<ID3D12Fence> opened;
                const HRESULT result = device->OpenSharedHandle(handle.value, IID_PPV_ARGS(&opened));
                print_nt_status("D3D12 OpenSharedHandle for WDDM control", result);
                if (SUCCEEDED(result) && opened)
                    std::printf("WDDM export control completed value=%llu\n",
                                static_cast<unsigned long long>(opened->GetCompletedValue()));
            }
            D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{sync.hSyncObject};
            print_nt_status("Close WDDM export control fence", destroy_sync(&destroy));
        }
        D3DKMT_DESTROYDEVICE destroy{owner.hDevice};
        print_nt_status("Close WDDM export control device", destroy_device(&destroy));
    }
    D3DKMT_CLOSEADAPTER close{adapter.hAdapter};
    print_nt_status("Close WDDM export control adapter", close_adapter(&close));
}

void public_fence_export_check(Context &venus, ID3D12Device *device,
                               ID3D12CommandQueue *queue, ID3D12Fence *reference)
{
    require(venus.report_external_semaphore_support() & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT,
            "experimental D3D12 fence export unavailable");
    const auto create = function<PFN_vkCreateSemaphore>(
        venus.get_device(venus.device, "vkCreateSemaphore"), "vkCreateSemaphore");
    const auto get_handle = function<PFN_vkGetSemaphoreWin32HandleKHR>(
        venus.get_device(venus.device, "vkGetSemaphoreWin32HandleKHR"), "vkGetSemaphoreWin32HandleKHR");
    const auto destroy = function<PFN_vkDestroySemaphore>(
        venus.get_device(venus.device, "vkDestroySemaphore"), "vkDestroySemaphore");

    constexpr uint64_t initial = 0x300000000ULL;
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    auto attributes = info<VkExportSemaphoreWin32HandleInfoKHR>(
        VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR);
    attributes.pAttributes = &security;
    attributes.dwAccess = GENERIC_ALL;
    auto exported = info<VkExportSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO);
    exported.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    exported.pNext = &attributes;
    auto type = info<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    type.initialValue = initial;
    type.pNext = &exported;
    auto create_info = info<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    create_info.pNext = &type;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    OwnedHandle handle, retained;
    ComPtr<ID3D12Fence> shared;

    try {
        check(create(venus.device, &create_info, nullptr, &semaphore), "create exportable Vulkan timeline");
        auto get = info<VkSemaphoreGetWin32HandleInfoKHR>(VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR);
        get.semaphore = semaphore;
        get.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
        check(get_handle(venus.device, &get, &handle.value), "export the Vulkan timeline handle");
        check(get_handle(venus.device, &get, &retained.value), "export an independent timeline handle");
        DWORD flags = 0;
        require(handle.value && retained.value && handle.value != retained.value &&
                GetHandleInformation(handle.value, &flags) && (flags & HANDLE_FLAG_INHERIT),
                "the exported NT handle did not keep its requested ownership and inheritance");
        report_nt_handle_type(handle.value);
        check_hr(device->OpenSharedHandle(handle.value, IID_PPV_ARGS(&shared)),
                 "D3D12 OpenSharedHandle on the Vulkan export");
        require(shared && shared->GetCompletedValue() == initial, "D3D12 saw the wrong initial fence value");
    } catch (...) {
        if (semaphore)
            destroy(venus.device, semaphore, nullptr);
        probe_d3d12_fence_open(device, reference);
        throw;
    }
    CloseHandle(handle.value);
    handle.value = nullptr;

    Event completed;
    ComPtr<ID3D12Fence> gpu_done;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu_done)), "create D3D12 completion fence");
    check_hr(gpu_done->SetEventOnCompletion(1, completed.handle), "observe completion of the D3D12 queue");
    check_hr(queue->Wait(shared.Get(), initial + 2), "hold the D3D12 queue on the Vulkan export");
    check_hr(queue->Signal(gpu_done.Get(), 1), "queue the D3D12 completion signal");
    venus.submit_public_signals(semaphore, 1, initial + 1, true);
    require(venus.wait_for_gpu(5000000) == VK_TIMEOUT && shared->GetCompletedValue() == initial &&
            WaitForSingleObject(completed.handle, 0) == WAIT_TIMEOUT, "Vulkan export signaled before GPU work");
    venus.unblock();
    venus.confirm();
    require(shared->GetCompletedValue() == initial + 2 &&
            WaitForSingleObject(completed.handle, 3000) == WAIT_OBJECT_0, "D3D12 did not see the exported GPU signal");

    venus.reset_submission();
    venus.submit(true, semaphore, initial + 3);
    require(venus.wait_for_gpu(5000000) == VK_TIMEOUT, "Vulkan export wait completed before D3D12 signaled");
    check_hr(queue->Signal(shared.Get(), initial + 3), "queue a D3D12 GPU signal to the Vulkan export");
    venus.confirm();
    destroy(venus.device, semaphore, nullptr);
    shared.Reset();

    check_hr(device->OpenSharedHandle(retained.value, IID_PPV_ARGS(&shared)),
             "reopen the retained NT handle after Vulkan destruction");
    require(shared && shared->GetCompletedValue() == initial + 3, "the retained handle lost its native payload");
    check_hr(shared->Signal(initial + 4), "signal the retained fence after Vulkan destruction");
    venus.close();
    std::puts("PASS: Vulkan exported a timeline usable in both directions by a native D3D12 queue.");
}

HANDLE inherit_handle(HANDLE handle)
{
    HANDLE inherited = nullptr;
    const HANDLE process = GetCurrentProcess();
    require(DuplicateHandle(process, handle, process, &inherited, 0, TRUE, DUPLICATE_SAME_ACCESS),
            "could not duplicate a handle for the child");
    return inherited;
}

HANDLE start_vulkan_fence_child(const wchar_t *icd, HANDLE shared, HANDLE ready,
                                 const wchar_t *mode = L"--vulkan-fence-child")
{
    OwnedHandle child_fence(inherit_handle(shared)), child_ready(inherit_handle(ready));
    HANDLE handles[] = {child_fence.value, child_ready.value};

    wchar_t exe[1024];
    const DWORD length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    require(length && length < std::size(exe), "could not locate the probe executable");
    std::wstring command = std::wstring(L"\"") + exe + L"\" " + mode + L" \"" +
        icd + L"\" " + std::to_wstring(reinterpret_cast<uintptr_t>(handles[0])) + L" " +
        std::to_wstring(reinterpret_cast<uintptr_t>(handles[1]));

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    require(size != 0, "could not size the child handle list");
    std::vector<std::byte> storage(size);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    require(InitializeProcThreadAttributeList(attributes, 1, 0, &size),
            "could not initialize the child handle list");
    STARTUPINFOEXW info{};
    info.StartupInfo.cb = sizeof(info);
    info.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    const BOOL started = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                   handles, sizeof(handles), nullptr, nullptr) &&
        CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                       nullptr, nullptr, &info.StartupInfo, &process);
    const DWORD error = started ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(attributes);
    if (!started)
        throw std::runtime_error("could not start the Vulkan child, Win32 error " + std::to_string(error));
    CloseHandle(process.hThread);
    return process.hProcess;
}

int vulkan_fence_child(const wchar_t *icd, HANDLE shared, HANDLE ready)
{
    require(std::freopen("child.out.txt", "w", stdout), "could not open child.out.txt");
    require(std::freopen("child.err.txt", "w", stderr), "could not open child.err.txt");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    OwnedHandle incoming(shared), started(ready);
    const HMODULE dll = LoadLibraryExW(icd, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                   LOAD_LIBRARY_SEARCH_SYSTEM32);
    require(dll != nullptr, "the Vulkan child could not load the installed Venus ICD");
    const auto loader = function<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(dll, "vk_icdGetInstanceProcAddr"), "Venus ICD entry point");
    const auto negotiate = function<PFN_vkNegotiateLoaderICDInterfaceVersion>(
        GetProcAddress(dll, "vk_icdNegotiateLoaderICDInterfaceVersion"), "ICD negotiation export");
    uint32_t version = 5;
    check(negotiate(&version), "ICD negotiation");
    const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20), "Venus ring marker");

    Context dependent(loader), independent(loader);
    require(dependent.adapter_id.deviceLUIDValid, "Venus child did not report an adapter LUID");
    Event dependent_done, independent_done;
    FenceBridge bridge(dll, dependent.queue, incoming.value);
    auto job = bridge.start(1);
    dependent.submit(true, job.semaphore);
    const LONG dependent_status = arm(marker, dependent, dependent_done, "Held child ring wake");
    const LONG signal_status = bridge.signal(dependent.queue, 2);
    print_nt_status("Queue child GPU fence value 2", signal_status);
    independent.submit(false);
    const LONG independent_status = arm(marker, independent, independent_done, "Independent child marker");
    const DWORD independent_before = independent_status == 0
        ? WaitForSingleObject(independent_done.handle, 250) : WAIT_FAILED;
    const DWORD dependent_before = WaitForSingleObject(dependent_done.handle, 0);
    const NTSTATUS producer_before = job.result(0);
    std::printf("Child held: dependent=%lu independent=%lu\n", dependent_before, independent_before);
    const bool held_correctly = dependent_status == 0 && signal_status == 0 &&
        producer_before == WAIT_TIMEOUT && dependent_before == WAIT_TIMEOUT && independent_before == WAIT_OBJECT_0;
    const bool notified = held_correctly && SetEvent(started.value);
    const bool transitioned = notified && job.result(4000) == 0;
    const DWORD dependent_after = WaitForSingleObject(dependent_done.handle, 3000);
    std::printf("Child released: verified=%d dependent=%lu\n", transitioned, dependent_after);

    require(held_correctly && notified, "independent progress or held ordering failed in the child");
    require(transitioned && dependent_after == WAIT_OBJECT_0, "the child timeline did not release in order");
    dependent.confirm();
    independent.confirm();
    job.release();
    bridge.close();
    independent.close();
    dependent.close();
    std::puts("PASS: child Vulkan work followed D3D12 fence value 1 and signaled value 2 through the same import.");
    return 0;
}

void cross_process_fence_check(const wchar_t *icd, ID3D12Device *device,
                               ID3D12CommandQueue *queue, ID3D12Fence *shared)
{
    ComPtr<ID3D12Fence> gate, returned;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "Create parent producer gate");
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&returned)), "Create parent completion fence");
    Event ready, committed;
    check_hr(returned->SetEventOnCompletion(1, committed.handle), "Register parent completion event");

    HANDLE nt = nullptr;
    check_hr(device->CreateSharedHandle(shared, nullptr, GENERIC_ALL, nullptr, &nt), "Export D3D12 fence NT handle");
    OwnedHandle handle(nt);
    check_hr(queue->Wait(gate.Get(), 1), "Hold parent D3D12 work");
    const HRESULT queued = queue->Signal(shared, 1);
    HRESULT wait_status = E_FAIL, return_status = E_FAIL;
    DWORD readiness = WAIT_FAILED, early_return = WAIT_FAILED;
    uint64_t early_value = UINT64_MAX;
    OwnedHandle child;
    try {
        check_hr(queued, "Queue parent fence value 1");
        child.value = start_vulkan_fence_child(icd, handle.value, ready.handle);
        const HANDLE states[] = {ready.handle, child.value};
        readiness = WaitForMultipleObjects(2, states, FALSE, 6000);
        if (readiness == WAIT_OBJECT_0) {
            wait_status = queue->Wait(shared, 2);
            if (SUCCEEDED(wait_status))
                return_status = queue->Signal(returned.Get(), 1);
            early_return = WaitForSingleObject(committed.handle, 0);
            early_value = shared->GetCompletedValue();
        }
    } catch (...) {
        gate->Signal(1);
        throw;
    }
    check_hr(gate->Signal(1), "Release parent D3D12 work");
    const DWORD returned_wait = SUCCEEDED(return_status) ? WaitForSingleObject(committed.handle, 5000) : WAIT_FAILED;
    const uint64_t final_value = shared->GetCompletedValue();
    if (SUCCEEDED(wait_status) && returned_wait != WAIT_OBJECT_0) {
        std::puts("Parent return wait failed; signaling fence value 2 for cleanup.");
        print_nt_status("Parent cleanup signal", shared->Signal(2));
    }
    const DWORD child_wait = WaitForSingleObject(child.value, 7000);
    DWORD child_exit = 1;
    if (child_wait == WAIT_OBJECT_0)
        GetExitCodeProcess(child.value, &child_exit);
    else
        TerminateProcess(child.value, 1);

    std::printf("Parent: ready=%lu held value=%llu return=%lu; released value=%llu return=%lu child exit=%lu\n",
                readiness, static_cast<unsigned long long>(early_value), early_return,
                static_cast<unsigned long long>(final_value), returned_wait, child_exit);
    require(readiness == WAIT_OBJECT_0, "the Vulkan child did not enter the held state");
    check_hr(wait_status, "Queue parent GPU wait on returned value 2");
    check_hr(return_status, "Queue parent completion signal");
    require(early_value == 0 && early_return == WAIT_TIMEOUT, "the shared fence escaped the hold");
    require(returned_wait == WAIT_OBJECT_0 && final_value == 2 &&
            returned->GetCompletedValue() == 1 && child_wait == WAIT_OBJECT_0 && child_exit == 0,
            "the cross-process round trip did not complete in order");
    std::puts("PASS: D3D12 and Venus exchanged both fence values across processes.");
}

void bridge_cancel_check(HMODULE dll, Context &dependent, ID3D12Device *device,
                         const wchar_t *cancel_name, const wchar_t *ready_name, bool restart)
{
    const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20), "Venus ring marker");
    OwnedHandle cancel(OpenEventW(SYNCHRONIZE, FALSE, cancel_name));
    OwnedHandle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name));
    require(cancel.value && ready.value, "could not open the bridge control events");
    Event dependent_done;
    ComPtr<ID3D12Fence> shared;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared)), "Create held D3D12 fence");

    HANDLE nt = nullptr;
    check_hr(device->CreateSharedHandle(shared.Get(), nullptr, GENERIC_ALL, nullptr, &nt),
             "Export held D3D12 fence");
    OwnedHandle handle(nt);
    const auto wait = imported_wait(dll);
    if (!restart) {
        const NTSTATUS timed_out = wait(dependent.queue, handle.value, 1, nullptr, nullptr, 25);
        print_nt_status("Wait on an unsignaled shared fence", timed_out);
        require(timed_out == STATUS_TIMEOUT, "Venus did not return a clean timeout");
    }
    std::optional<FenceBridge> bridge;
    std::optional<FenceBridgeWait> bridge_wait;
    std::optional<FenceBridgeWait> higher_wait;
    if (restart) {
        bridge.emplace(dll, dependent.queue, handle.value);
        higher_wait.emplace(bridge->start(2));
        bridge_wait.emplace(bridge->start(1));
    }
    dependent.submit(true, bridge_wait ? bridge_wait->semaphore : VK_NULL_HANDLE);
    require(arm(marker, dependent, dependent_done, "Held Vulkan submission") == 0,
            "could not wake the dependent ring");
    require(WaitForSingleObject(dependent_done.handle, 100) == WAIT_TIMEOUT &&
            dependent.fence_status() == VK_NOT_READY && dependent.readback() == 0,
            "the dependent GPU work did not stay pending");
    require(shared->GetCompletedValue() == 0, "the unsignaled fence did not stay pending");

    NTSTATUS status;
    if (bridge_wait) {
        require(bridge_wait->result(0) == STATUS_TIMEOUT, "the fence bridge completed before restart");
        require(SetEvent(ready.value), "could not report bridge readiness");
        status = bridge_wait->result(50000);
    } else {
        status = wait(dependent.queue, handle.value, 1, cancel.value, ready.value, 50000);
    }
    print_nt_status("Pending Venus shared fence wait", status);
    const uint64_t value = shared->GetCompletedValue();
    const HRESULT removed = device->GetDeviceRemovedReason();
    std::printf("Shared fence after wake: value=0x%llx removed=0x%08lx\n",
                static_cast<unsigned long long>(value), static_cast<unsigned long>(removed));
    require(value == 0 || value == UINT64_MAX, "the unsignaled fence reported unexpected progress");

    if (restart) {
        require(status == status_device_removed && FAILED(removed), "Venus did not report device removal");
        require(higher_wait->result(3000) == status_device_removed, "the higher wait missed device removal");
        const VkResult gpu = dependent.wait_for_gpu(1000000000ULL);
        std::printf("Pending Vulkan fence after removal: %d\n", gpu);
        require(gpu == VK_ERROR_DEVICE_LOST, "the pending Vulkan wait did not return VK_ERROR_DEVICE_LOST");
        bridge_wait->release();
        higher_wait->release();
        bridge->close();
        dependent.close();
        std::puts("PASS: pending Vulkan work retired on adapter removal without a timeline signal.");
    } else {
        require(status == status_cancelled && removed == S_OK, "explicit cancellation did not leave the device healthy");
        require(dependent.fence_status() == VK_NOT_READY && dependent.readback() == 0,
                "Vulkan work ran during explicit cancellation");
        std::puts("Explicit cancellation left the GPU wait pending. Releasing the test timeline for cleanup.");
        dependent.unblock();
        require(arm(marker, dependent, dependent_done, "Cleanup ring wake") == 0, "could not wake the test ring");
        dependent.confirm();
        dependent.close();
        std::puts("PASS: explicit bridge cancellation left the pending Vulkan work untouched.");
    }
}

void d3d12_wait_before_signal_check(ID3D12Device *device, ID3D12CommandQueue *queue)
{
    constexpr uint32_t expected[] = {0x78a1c3e5, 0xb204d6f8};
    std::array<ComPtr<ID3D12CommandAllocator>, 2> allocators;
    std::array<ComPtr<ID3D12GraphicsCommandList>, 2> lists;
    std::array<ComPtr<ID3D12Resource>, 2> sources, destinations;
    const D3D12_RANGE no_read{0, 0}, word_range{0, sizeof(uint32_t)};
    for (size_t i = 0; i < lists.size(); ++i) {
        sources[i] = d3d12_buffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        destinations[i] = d3d12_buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        void *mapped = nullptr;
        check_hr(sources[i]->Map(0, &no_read, &mapped), "map copy source");
        std::memcpy(mapped, &expected[i], sizeof(expected[i]));
        sources[i]->Unmap(0, &word_range);
        check_hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&allocators[i])), "create allocator");
        check_hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(),
                                           nullptr, IID_PPV_ARGS(&lists[i])), "create copy list");
        lists[i]->CopyBufferRegion(destinations[i].Get(), 0, sources[i].Get(), 0, sizeof(expected[i]));
        check_hr(lists[i]->Close(), "close copy list");
    }

    std::array<ComPtr<ID3D12Fence>, 4> fences;
    for (auto &object : fences)
        check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&object)),
                 "create ordinary D3D12 fence");
    const auto &[start, fence, gate, done] = fences;
    for (uint64_t value = 1; value <= 16; ++value) {
        Event enqueued, fence_event, done_event;
        check_hr(fence->SetEventOnCompletion(value, fence_event.handle), "arm completion F");
        check_hr(done->SetEventOnCompletion(value, done_event.handle), "arm completion after B");
        check_hr(queue->Wait(start.Get(), value), "hold A until B has queued");

        std::atomic<unsigned> stage{0};
        HRESULT signal_result = E_FAIL, wait_result = E_FAIL, done_result = E_FAIL;
        std::jthread submitter([&] {
            ID3D12CommandList *list = lists[0].Get();
            queue->ExecuteCommandLists(1, &list);
            stage = 1;
            signal_result = queue->Signal(fence.Get(), value);
            stage = 2;
            wait_result = queue->Wait(gate.Get(), value);
            stage = 3;
            list = lists[1].Get();
            queue->ExecuteCommandLists(1, &list);
            stage = 4;
            done_result = queue->Signal(done.Get(), value);
            stage = 5;
            SetEvent(enqueued.handle);
        });

        const DWORD queued = WaitForSingleObject(enqueued.handle, 500);
        const unsigned held_stage = stage.load();
        const HRESULT released = start->Signal(value);
        const DWORD before_gate = WaitForSingleObject(fence_event.handle, 1000);
        const uint64_t seen_fence = fence->GetCompletedValue();
        const uint64_t seen_done = done->GetCompletedValue();
        std::printf("Round %llu: submit stage=%u queued=%lu release=0x%08lx "
                    "F wait=%lu F=%llu B=%llu before G\n",
                    static_cast<unsigned long long>(value), held_stage, queued,
                    static_cast<unsigned long>(released), before_gate,
                    static_cast<unsigned long long>(seen_fence),
                    static_cast<unsigned long long>(seen_done));
        if (before_gate != WAIT_OBJECT_0 || seen_fence != value)
            std::puts("F did not retire before G. Signaling G for cleanup only.");
        const HRESULT gate_result = gate->Signal(value);
        const DWORD completed = WaitForSingleObject(done_event.handle, 1000);
        submitter.join();
        check_hr(released, "release initial hold");
        check_hr(signal_result, "queue signal F");
        check_hr(wait_result, "queue wait G");
        check_hr(done_result, "queue completion after B");
        check_hr(gate_result, "CPU signal G");
        require(queued == WAIT_OBJECT_0, "D3D12 submitter blocked before B was queued");
        require(before_gate == WAIT_OBJECT_0 && seen_fence == value && seen_done < value,
                "F must complete while B is still held by G");
        require(completed == WAIT_OBJECT_0 && done->GetCompletedValue() == value,
                "B did not complete after CPU signal G");
    }
    for (size_t i = 0; i < destinations.size(); ++i) {
        void *mapped = nullptr;
        check_hr(destinations[i]->Map(0, &word_range, &mapped), "map copy readback");
        uint32_t actual = 0;
        std::memcpy(&actual, mapped, sizeof(actual));
        destinations[i]->Unmap(0, &no_read);
        require(actual == expected[i], "D3D12 dependency copy readback mismatch");
    }
    std::puts("PASS: A signaled F before the CPU released G, and B completed after G.");
}

void phase1_fence_lifetime_check(HMODULE dll, Context &producer, LUID luid)
{
    const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    const auto open_adapter = function<PFND3DKMT_OPENADAPTERFROMLUID>(
        GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"), "D3DKMTOpenAdapterFromLuid");
    const auto close_adapter = function<PFND3DKMT_CLOSEADAPTER>(
        GetProcAddress(gdi, "D3DKMTCloseAdapter"), "D3DKMTCloseAdapter");
    const auto create_device = function<PFND3DKMT_CREATEDEVICE>(
        GetProcAddress(gdi, "D3DKMTCreateDevice"), "D3DKMTCreateDevice");
    const auto destroy_device = function<PFND3DKMT_DESTROYDEVICE>(
        GetProcAddress(gdi, "D3DKMTDestroyDevice"), "D3DKMTDestroyDevice");
    const auto create_sync = function<PFND3DKMT_CREATESYNCHRONIZATIONOBJECT2>(
        GetProcAddress(gdi, "D3DKMTCreateSynchronizationObject2"), "D3DKMTCreateSynchronizationObject2");
    const auto destroy_sync = function<PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT>(
        GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject"), "D3DKMTDestroySynchronizationObject");
    const auto share_sync = function<PFND3DKMT_SHAREOBJECTS>(
        GetProcAddress(gdi, "D3DKMTShareObjects"), "D3DKMTShareObjects");
    const auto open_sync = function<PFND3DKMT_OPENSYNCOBJECTFROMNTHANDLE2>(
        GetProcAddress(gdi, "D3DKMTOpenSyncObjectFromNtHandle2"), "D3DKMTOpenSyncObjectFromNtHandle2");
    const auto open = function<OpenQueueFence>(VENUS_EXPORT(dll, "vgpuVenusOpenQueueFence", 12), "Venus fence open");
    const auto signal = function<SignalQueueFence>(VENUS_EXPORT(dll, "vgpuVenusSignalQueueFence", 16), "Venus fence signal");
    const auto close = function<CloseQueueFence>(VENUS_EXPORT(dll, "vgpuVenusCloseQueueFence", 8), "Venus fence close");

    struct Resources {
        PFND3DKMT_CLOSEADAPTER close_adapter;
        PFND3DKMT_DESTROYDEVICE destroy_device;
        PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy_sync;
        CloseQueueFence close;
        VkQueue queue;
        D3DKMT_HANDLE adapter = 0, owner = 0, observer = 0;
        D3DKMT_HANDLE original = 0, retained = 0, imported = 0;
        ~Resources()
        {
            if (imported) close(queue, imported);
            for (auto handle : {retained, original}) {
                if (handle) {
                    D3DKMT_DESTROYSYNCHRONIZATIONOBJECT request{handle};
                    print_nt_status("Close lifetime probe fence", destroy_sync(&request));
                }
            }
            for (auto handle : {observer, owner}) {
                if (handle) {
                    D3DKMT_DESTROYDEVICE request{handle};
                    print_nt_status("Close lifetime probe WDDM device", destroy_device(&request));
                }
            }
            if (adapter) {
                D3DKMT_CLOSEADAPTER request{adapter};
                print_nt_status("Close lifetime probe WDDM adapter", close_adapter(&request));
            }
        }
    } handles{close_adapter, destroy_device, destroy_sync, close, producer.queue};
    const auto check_status = [](const char *label, NTSTATUS status) {
        print_nt_status(label, status);
        require(status == 0, label);
    };

    D3DKMT_OPENADAPTERFROMLUID adapter{};
    adapter.AdapterLuid = luid;
    check_status("Open WDDM adapter", open_adapter(&adapter));
    handles.adapter = adapter.hAdapter;
    for (auto *handle : {&handles.owner, &handles.observer}) {
        D3DKMT_CREATEDEVICE request{};
        request.hAdapter = handles.adapter;
        check_status("Create WDDM device", create_device(&request));
        *handle = request.hDevice;
    }
    D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create{};
    create.hDevice = handles.owner;
    create.Info.Type = D3DDDI_MONITORED_FENCE;
    create.Info.Flags.Shared = 1;
    create.Info.Flags.NtSecuritySharing = 1;
    check_status("Create scheduler-style shared monitored fence", create_sync(&create));
    handles.original = create.hSyncObject;
    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    OwnedHandle nt;
    check_status("Share scheduler-style fence", share_sync(1, &handles.original, &attributes,
                 STANDARD_RIGHTS_READ | D3DDDI_SYNC_OBJECT_SIGNAL, &nt.value));
    D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 mapping{};
    mapping.hNtHandle = nt.value;
    mapping.hDevice = handles.observer;
    mapping.Flags.NoWait = 1;
    mapping.MonitoredFence.EngineAffinity = 1;
    check_status("Open with production producer mapping flags", open_sync(&mapping));
    handles.retained = mapping.hSyncObject;
    std::printf("Retained handle returned CPU mapping=%d GPU mapping=%d\n",
                mapping.MonitoredFence.FenceValueCPUVirtualAddress != nullptr,
                mapping.MonitoredFence.FenceValueGPUVirtualAddress != 0);
    require(mapping.MonitoredFence.FenceValueCPUVirtualAddress &&
            mapping.MonitoredFence.FenceValueGPUVirtualAddress,
            "mapped open did not provide both addresses");
    check_status("Open same fence on Venus producer", open(producer.queue, nt.value, &handles.imported));
    require(CloseHandle(nt.value), "close exported NT handle");
    nt.value = nullptr;

    const auto fence_value = [&] {
        uint64_t value = UINT64_MAX;
        require(ReadProcessMemory(GetCurrentProcess(), mapping.MonitoredFence.FenceValueCPUVirtualAddress,
                                  &value, sizeof(value), nullptr), "read retained fence CPU mapping");
        return value;
    };
    require(fence_value() == 0, "new fence did not start at zero");
    Event release_watchdog;
    constexpr uint64_t target = 1;
    bool watchdog_released = false;
    bool released = false;
    std::exception_ptr watchdog_error;
    producer.submit(true);
    std::jthread watchdog([&] {
        if (WaitForSingleObject(release_watchdog.handle, 1500) == WAIT_TIMEOUT) {
            try {
                producer.unblock();
                watchdog_released = true;
            } catch (...) {
                watchdog_error = std::current_exception();
            }
        }
    });
    try {
        check_status("Queue scheduler marker and signal", signal(producer.queue, handles.imported, target));
        D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy{handles.original};
        check_status("Close original fence with marker held", destroy_sync(&destroy));
        handles.original = 0;
        D3DKMT_DESTROYDEVICE destroy_owner{handles.owner};
        check_status("Destroy original owner's WDDM device", destroy_device(&destroy_owner));
        handles.owner = 0;
        require(fence_value() == 0 && producer.fence_status() == VK_NOT_READY,
                "signal visible while the GPU work was held");
        SetEvent(release_watchdog.handle);
        watchdog.join();
        if (watchdog_error)
            std::rethrow_exception(watchdog_error);
        require(!watchdog_released, "creator teardown did not finish within the held window");

        producer.unblock();
        released = true;
        producer.confirm();
        const auto deadline = GetTickCount64() + 2000;
        while (fence_value() == 0 && GetTickCount64() < deadline)
            Sleep(1);
        require(fence_value() == target, "retained mapping did not see the scheduler publication");
        check_status("Close Venus producer fence", close(producer.queue, handles.imported));
        handles.imported = 0;
        require(fence_value() == target, "observer mapping changed on producer handle close");
    } catch (...) {
        SetEvent(release_watchdog.handle);
        if (watchdog.joinable())
            watchdog.join();
        if (!released && !watchdog_released)
            producer.unblock();
        throw;
    }
    std::puts("PASS: the retained mapping observed the ordered signal across creator teardown.");
}

enum class FenceCheck {
    forward, reverse, public_import, public_export, public_restart, cross_process,
    cancel, restart, marker_lateness, d3d12_forward_progress, marker_independence,
    marker_process_parent, marker_process_child, phase1_fence_lifetime,
};

struct MarkerProcessEvents {
    HANDLE observed;
    HANDLE released;
};

void trace_marker_boundary(const char *name)
{
    if (!GetEnvironmentVariableW(L"VGPU_PHASE2_HOL_TRACE", nullptr, 0))
        return;
    LARGE_INTEGER qpc, frequency;
    FILETIME time;
    QueryPerformanceCounter(&qpc);
    GetSystemTimePreciseAsFileTime(&time);
    QueryPerformanceFrequency(&frequency);
    const uint64_t filetime = (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    std::printf("HOL trace: %s qpc=%lld frequency=%lld utc_filetime=%llu parent_pid=%lu\n",
                name, qpc.QuadPart, frequency.QuadPart, static_cast<unsigned long long>(filetime),
                GetCurrentProcessId());
}

void marker_process_parent(const wchar_t *icd, Context &held, ID3D12Fence *fence,
                           uint32_t imported, SignalQueueFence signal)
{
    Event published, observed, released;
    check_hr(fence->SetEventOnCompletion(1, published.handle), "arm held WDDM marker");
    const bool baseline = GetEnvironmentVariableW(L"VGPU_PHASE2_HOL_BASELINE", nullptr, 0) != 0;
    held.submit(!baseline);
    require(signal(held.queue, imported, 1) == 0, "queue held WDDM marker");
    trace_marker_boundary(baseline ? "control marker submitted" : "held marker submitted");
    OwnedHandle child;
    try {
        child.value = start_vulkan_fence_child(icd, observed.handle, released.handle,
                                               L"--marker-process-child");
    } catch (...) {
        held.unblock();
        throw;
    }

    const HANDLE states[] = {observed.handle, child.value};
    const DWORD child_observed = WaitForMultipleObjects(2, states, FALSE, 8000);
    const DWORD held_before = WaitForSingleObject(published.handle, 0);
    std::printf("Parent during hold: child observed=%lu held marker=%lu\n",
                child_observed, held_before);
    trace_marker_boundary(baseline ? "control window ended" : "releasing held marker");
    if (!baseline)
        held.unblock();
    trace_marker_boundary(baseline ? "control release notified" : "host signal returned");
    require(SetEvent(released.handle), "tell the child the hold was released");
    const DWORD held_after = baseline ? held_before : WaitForSingleObject(published.handle, 2000);
    const DWORD child_wait = WaitForSingleObject(child.value, 5000);
    DWORD child_exit = 1;
    if (child_wait == WAIT_OBJECT_0)
        GetExitCodeProcess(child.value, &child_exit);
    else
        TerminateProcess(child.value, 1);
    std::printf("Parent after release: held marker=%lu child exit=%lu\n",
                held_after, child_exit);
    require(child_observed == WAIT_OBJECT_0 && held_before == (baseline ? WAIT_OBJECT_0 : WAIT_TIMEOUT) &&
            held_after == WAIT_OBJECT_0 && child_wait == WAIT_OBJECT_0 && child_exit == 0,
            "cross-process marker check did not complete cleanly");
    held.confirm();
}

void marker_process_child(Context &venus, ID3D12Device *device, ID3D12CommandQueue *queue,
                          ID3D12Fence *venus_fence, uint32_t imported, SignalQueueFence signal,
                          Marker marker, const MarkerProcessEvents &control)
{
    using Clock = std::chrono::steady_clock;
    using Microseconds = std::chrono::duration<double, std::micro>;
    auto source = d3d12_buffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = d3d12_buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    const D3D12_RANGE no_read{0, 0}, word_range{0, sizeof(uint32_t)};
    void *mapped = nullptr;
    check_hr(source->Map(0, &no_read, &mapped), "map D3D12 source");
    std::memcpy(mapped, &gpu_word, sizeof(gpu_word));
    source->Unmap(0, &word_range);

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> native;
    check_hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
             "create D3D12 copy allocator");
    check_hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&commands)), "create D3D12 copy list");
    commands->CopyBufferRegion(readback.Get(), 0, source.Get(), 0, sizeof(gpu_word));
    check_hr(commands->Close(), "close D3D12 copy list");
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&native)), "create D3D12 fence");
    Event vgpu_event, host_event, native_event;
    check_hr(venus_fence->SetEventOnCompletion(1, vgpu_event.handle), "arm child Venus WDDM fence");
    check_hr(native->SetEventOnCompletion(1, native_event.handle), "arm child D3D12 fence");

    const auto publication = GetEnvironmentVariableW(L"VGPU_PHASE1_CPU_PUBLISH", nullptr, 0);
    const bool cpu_publish = publication != 0;
    venus.submit(false);
    if (!cpu_publish)
        require(signal(venus.queue, imported, 1) == 0, "queue child Venus WDDM marker");
    require(arm(marker, venus, host_event, "Child host-ring marker") == 0, "queue child host marker");

    HRESULT publication_result = E_PENDING;
    std::jthread publisher;
    if (cpu_publish) {
        publisher = std::jthread([&] {
            if (WaitForSingleObject(host_event.handle, 5000) == WAIT_OBJECT_0 &&
                venus.wait_for_gpu(500000000) == VK_SUCCESS)
                publication_result = venus_fence->Signal(1);
        });
        check_hr(queue->Wait(venus_fence, 1), "queue dependent D3D12 wait on relayed signal");
    }
    std::puts("Child is submitting independent D3D12 work.");
    const bool desktop_check = GetEnvironmentVariableW(L"VGPU_PHASE2_HOL_DESKTOP", nullptr, 0) != 0;
    HMODULE dwm = desktop_check ? LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
    using Flush = HRESULT (WINAPI *)();
    const auto flush = dwm ? function<Flush>(GetProcAddress(dwm, "DwmFlush"), "DwmFlush") : nullptr;
    std::vector<std::pair<Clock::time_point, double>> desktop_flushes;
    HRESULT flush_result = S_OK;
    std::jthread desktop_observer;
    if (flush) {
        desktop_observer = std::jthread([&](std::stop_token stop) {
            while (!stop.stop_requested()) {
                const auto start = Clock::now();
                flush_result = flush();
                if (FAILED(flush_result))
                    break;
                const auto end = Clock::now();
                desktop_flushes.emplace_back(end, Microseconds(end - start).count());
                Sleep(8);
            }
        });
    }
    Clock::time_point native_observed;
    DWORD native_result = WAIT_FAILED;
    std::jthread native_observer([&] {
        native_result = WaitForSingleObject(native_event.handle, 12000);
        native_observed = Clock::now();
    });
    ID3D12CommandList *submitted = commands.Get();
    const auto execute_begin = Clock::now();
    queue->ExecuteCommandLists(1, &submitted);
    const auto execute_end = Clock::now();
    check_hr(queue->Signal(native.Get(), 1), "queue child D3D12 completion");
    const auto signal_end = Clock::now();

    const VkResult gpu = venus.wait_for_gpu(500000000);
    const uint32_t word = gpu == VK_SUCCESS ? venus.readback() : 0;
    const DWORD host = WaitForSingleObject(host_event.handle, 250);
    const DWORD wddm = WaitForSingleObject(vgpu_event.handle, 250);
    DWORD d3d = WaitForSingleObject(native_event.handle, 250);
    DWORD last_wddm = wddm;
    if (desktop_check) {
        std::this_thread::sleep_until(execute_begin + std::chrono::seconds(2));
        d3d = WaitForSingleObject(native_event.handle, 0);
        last_wddm = WaitForSingleObject(vgpu_event.handle, 0);
        std::printf("Observation at %.1f ms before parent release: WDDM=%lu D3D12=%lu\n",
                    Microseconds(Clock::now() - execute_begin).count() / 1000, last_wddm, d3d);
    }
    std::printf("Parent held: child Vulkan=%d word=0x%08x host=%lu WDDM=%lu D3D12=%lu\n",
                gpu, word, host, wddm, d3d);
    if (cpu_publish) {
        publisher.join();
        check_hr(publication_result, "publish completed host work through the WDDM fence handle");
        require(last_wddm == WAIT_OBJECT_0 && venus_fence->GetCompletedValue() == 1,
                "relayed fence did not complete during the unrelated hold");
    }
    require(SetEvent(control.observed), "report child completion observations");
    require(WaitForSingleObject(control.released, 8000) == WAIT_OBJECT_0,
            "parent did not release its marker");
    const auto release_observed = Clock::now();
    require(gpu == VK_SUCCESS && word == gpu_word, "child Vulkan work did not complete during the hold");
    require(WaitForSingleObject(host_event.handle, 2000) == WAIT_OBJECT_0 &&
            WaitForSingleObject(vgpu_event.handle, 2000) == WAIT_OBJECT_0 &&
            WaitForSingleObject(native_event.handle, 2000) == WAIT_OBJECT_0 &&
            venus_fence->GetCompletedValue() == 1 && native->GetCompletedValue() == 1,
            "child fences did not complete after the hold ended");
    native_observer.join();
    if (desktop_observer.joinable()) {
        desktop_observer.request_stop();
        desktop_observer.join();
        std::vector<double> completed_during_hold;
        double max_flush = 0;
        for (const auto &[end, duration] : desktop_flushes) {
            max_flush = std::max(max_flush, duration);
            if (end < release_observed)
                completed_during_hold.push_back(duration);
        }
        std::sort(completed_during_hold.begin(), completed_during_hold.end());
        const size_t count = completed_during_hold.size();
        std::printf("DwmFlush desktop proxy: completed_before_release=%zu p99_us=%.1f "
                    "max_including_release_us=%.1f result=0x%08lx\n", count,
                    count ? completed_during_hold[(count * 99 + 99) / 100 - 1] : 0.0,
                    max_flush, static_cast<unsigned long>(flush_result));
        FreeLibrary(dwm);
    }
    require(native_result == WAIT_OBJECT_0, "D3D12 fence observer did not see completion");
    std::printf("Phase 1 D3D12 timing: ExecuteCommandLists=%.1f us Signal=%.1f us "
                "submit to fence event=%.1f us fence event relative to observed parent release=%.1f us\n",
                Microseconds(execute_end - execute_begin).count(),
                Microseconds(signal_end - execute_end).count(),
                Microseconds(native_observed - execute_begin).count(),
                Microseconds(native_observed - release_observed).count());
    check_hr(readback->Map(0, &word_range, &mapped), "map child D3D12 readback");
    uint32_t actual = 0;
    std::memcpy(&actual, mapped, sizeof(actual));
    readback->Unmap(0, &no_read);
    require(actual == gpu_word, "child D3D12 copy was incorrect");
    std::printf("Cross-process marker progress during hold: host=%s WDDM=%s D3D12=%s\n",
                host == WAIT_OBJECT_0 ? "completed" : "pending",
                last_wddm == WAIT_OBJECT_0 ? "completed" : "pending",
                d3d == WAIT_OBJECT_0 ? "completed" : "pending");
}

void marker_independence_check(Context &held, Context &independent, ID3D12Fence *first,
                               ID3D12Fence *second, uint32_t first_handle,
                               uint32_t second_handle, SignalQueueFence signal, Marker marker)
{
    Event first_done, second_done, host_done;
    check_hr(first->SetEventOnCompletion(1, first_done.handle), "arm held WDDM marker");
    check_hr(second->SetEventOnCompletion(1, second_done.handle), "arm independent WDDM marker");

    held.submit(true);
    const LONG first_status = signal(held.queue, first_handle, 1);
    independent.submit(false);
    const LONG second_status = signal(independent.queue, second_handle, 1);
    const LONG host_status = arm(marker, independent, host_done, "Independent host");
    print_nt_status("Held WDDM marker submission", first_status);
    print_nt_status("Independent WDDM marker submission", second_status);

    const VkResult gpu_before = independent.wait_for_gpu(250000000);
    const uint32_t word_before = gpu_before == VK_SUCCESS ? independent.readback() : 0;
    const DWORD host_before = WaitForSingleObject(host_done.handle, 250);
    const DWORD direct_before = WaitForSingleObject(second_done.handle, 250);
    const DWORD held_before = WaitForSingleObject(first_done.handle, 0);
    const auto independent_value = second->GetCompletedValue();
    std::printf("Held A: A WDDM=%lu B Vulkan=%d readback=0x%08x B host event=%lu "
                "B WDDM=%lu B value=%llu\n", held_before, gpu_before, word_before,
                host_before, direct_before, static_cast<unsigned long long>(independent_value));

    held.unblock();
    const DWORD held_after = WaitForSingleObject(first_done.handle, 2000);
    const DWORD direct_after = WaitForSingleObject(second_done.handle, 2000);
    const DWORD host_after = WaitForSingleObject(host_done.handle, 2000);
    std::printf("Released A: A WDDM=%lu B WDDM=%lu B host event=%lu\n",
                held_after, direct_after, host_after);
    require(first_status == 0 && second_status == 0 && host_status == 0,
            "the probe could not submit all markers");
    require(held_before == WAIT_TIMEOUT, "the held WDDM marker completed early");
    require(held_after == WAIT_OBJECT_0 && direct_after == WAIT_OBJECT_0 &&
            host_after == WAIT_OBJECT_0, "a marker did not complete after releasing A");
    require(gpu_before == VK_SUCCESS && word_before == gpu_word,
            "independent Vulkan work did not complete while A was held");
    require(host_before == WAIT_OBJECT_0 || host_before == WAIT_TIMEOUT, "invalid host wait result");
    require((direct_before == WAIT_OBJECT_0 && independent_value == 1) ||
            (direct_before == WAIT_TIMEOUT && independent_value <= 1),
            "invalid WDDM wait result or fence value");
    held.confirm();
    independent.confirm();
    std::printf("Independent marker progress during hold: host=%s WDDM=%s\n",
                host_before == WAIT_OBJECT_0 ? "completed" : "pending",
                direct_before == WAIT_OBJECT_0 ? "completed" : "pending");
}

int d3d12_fence_check(FenceCheck mode, const wchar_t *cancel_event = nullptr,
                       const wchar_t *ready_event = nullptr,
                       const MarkerProcessEvents *process_events = nullptr)
{
    const auto dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    require(dxgi && d3d12, "could not load system DXGI/D3D12");
    const auto create_factory = function<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi, "CreateDXGIFactory1"), "system DXGI factory entry point");
    const auto create_device = function<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12, "D3D12CreateDevice"), "system D3D12 device entry point");
    ComPtr<ID3D12Device> device;

    // Let the installed Vulkan loader initialize the ICD for Triton
    // before making any calls through a private ICD entry point.
    check_hr(create_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
    const LUID luid = device->GetAdapterLuid();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    check_hr(create_factory(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
    check_hr(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), "Find D3D12 adapter by LUID");
    DXGI_ADAPTER_DESC1 adapter_desc{};
    check_hr(adapter->GetDesc1(&adapter_desc), "Get D3D12 adapter description");
    require(adapter_desc.VendorId == 0x1af4 && adapter_desc.DeviceId == 0x1050,
            "default D3D12 adapter is not the VirtIO GPU");
    const HMODULE dll = GetModuleHandleW(installed_icd);
    require(dll != nullptr, "D3D12 did not load the installed Venus ICD");
    wchar_t module_path[1024];
    const DWORD length = GetModuleFileNameW(dll, module_path, static_cast<DWORD>(std::size(module_path)));
    require(length && length < std::size(module_path), "could not read the loaded Venus ICD path");
    std::printf("D3D12 loaded Venus ICD: %ls\n", module_path);
    const auto loader = function<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(dll, "vk_icdGetInstanceProcAddr"), "installed Venus ICD entry point");

    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    check_hr(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "Create D3D12 queue");
    if (mode == FenceCheck::d3d12_forward_progress) {
        d3d12_wait_before_signal_check(device.Get(), queue.Get());
        return 0;
    }
    ComPtr<ID3D12Fence> shared_fence, completion;
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence)), "Create shared D3D12 fence");
    if (mode == FenceCheck::cross_process) {
        cross_process_fence_check(module_path, device.Get(), queue.Get(), shared_fence.Get());
        return 0;
    }
    const bool public_mode = mode == FenceCheck::public_import ||
                             mode == FenceCheck::public_export || mode == FenceCheck::public_restart;
    Context venus(loader, public_mode);
    if (!public_mode)
        venus.report_external_semaphore_support();
    require(venus.adapter_id.deviceLUIDValid &&
            !std::memcmp(&adapter_desc.AdapterLuid, venus.adapter_id.deviceLUID, VK_LUID_SIZE),
            "system D3D12 and Venus are on different adapters");

    if (mode == FenceCheck::phase1_fence_lifetime) {
        phase1_fence_lifetime_check(dll, venus, luid);
        venus.close();
        return 0;
    }

    if (mode == FenceCheck::cancel || mode == FenceCheck::restart) {
        bridge_cancel_check(dll, venus, device.Get(), cancel_event, ready_event, mode == FenceCheck::restart);
        return 0;
    }
    if (mode == FenceCheck::public_import) {
        public_fence_import_check(dll, venus, device.Get(), queue.Get(), shared_fence.Get());
        return 0;
    }
    if (mode == FenceCheck::public_export) {
        public_fence_export_check(venus, device.Get(), queue.Get(), shared_fence.Get());
        return 0;
    }
    if (mode == FenceCheck::public_restart) {
        public_fence_restart_check(dll, venus, device.Get(), shared_fence.Get(), ready_event);
        return 0;
    }
    if (mode == FenceCheck::reverse) {
        d3d12_to_vulkan_check(dll, venus, device.Get(), queue.Get(), shared_fence.Get());
        return 0;
    }
    check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completion)), "Create D3D12 completion fence");

    const auto open = function<OpenQueueFence>(VENUS_EXPORT(dll, "vgpuVenusOpenQueueFence", 12), "Venus fence open");
    const auto signal = function<SignalQueueFence>(VENUS_EXPORT(dll, "vgpuVenusSignalQueueFence", 16), "Venus fence signal");
    const auto close = function<CloseQueueFence>(VENUS_EXPORT(dll, "vgpuVenusCloseQueueFence", 8), "Venus fence close");
    HANDLE nt = nullptr;
    check_hr(device->CreateSharedHandle(shared_fence.Get(), nullptr, GENERIC_ALL, nullptr, &nt), "Export D3D12 fence NT handle");
    uint32_t imported = 0;
    const LONG opened = open(venus.queue, nt, &imported);
    print_nt_status("Open D3D12 fence on Venus WDDM device", opened);
    if (opened != 0 || !imported) {
        diagnose_fence_open(luid, nt, venus.queue, open, close);
        CloseHandle(nt);
        std::puts("Closing Venus context and diagnostic D3D12 objects.");
        venus.close();
        std::puts("Releasing D3D12 completion fence.");
        completion.Reset();
        std::puts("Releasing D3D12 shared fence.");
        shared_fence.Reset();
        std::puts("Releasing D3D12 queue.");
        queue.Reset();
        std::puts("Releasing D3D12 device.");
        device.Reset();
        std::puts("BLOCKED: the private path could not open the D3D12 shared fence.");
        return 2;
    }
    CloseHandle(nt);

    if (mode == FenceCheck::marker_process_parent || mode == FenceCheck::marker_process_child) {
        if (process_events) {
            const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20),
                                                 "Venus host ring marker");
            marker_process_child(venus, device.Get(), queue.Get(), shared_fence.Get(),
                                 imported, signal, marker, *process_events);
        } else {
            marker_process_parent(module_path, venus, shared_fence.Get(), imported, signal);
        }
        require(close(venus.queue, imported) == 0, "close cross-process test fence");
        venus.close();
        return 0;
    }

    if (mode == FenceCheck::marker_independence) {
        Context independent(loader);
        ComPtr<ID3D12Fence> second;
        check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&second)),
                 "create independent shared WDDM fence");
        HANDLE second_nt = nullptr;
        check_hr(device->CreateSharedHandle(second.Get(), nullptr, GENERIC_ALL, nullptr, &second_nt),
                 "export independent WDDM fence handle");
        uint32_t second_handle = 0;
        const LONG status = open(independent.queue, second_nt, &second_handle);
        CloseHandle(second_nt);
        require(status == 0 && second_handle, "open independent WDDM fence on Venus");
        const auto marker = function<Marker>(VENUS_EXPORT(dll, "vgpuVenusArmQueueFence", 20),
                                             "Venus host ring marker");
        marker_independence_check(venus, independent, shared_fence.Get(), second.Get(),
                                  imported, second_handle, signal, marker);
        require(close(independent.queue, second_handle) == 0, "close independent WDDM fence");
        require(close(venus.queue, imported) == 0, "close held WDDM fence");
        independent.close();
        venus.close();
        std::puts("PASS: measured independent marker progress.");
        return 0;
    }

    if (mode == FenceCheck::marker_lateness) {
        venus.bench_marker_lateness(shared_fence.Get(), imported, signal);
        require(close(venus.queue, imported) == 0, "close marker test fence");
        venus.close();
        std::puts("PASS: marker hold and burst timing patterns completed.");
        return 0;
    }

    constexpr uint32_t copy_word = 0x682da47b;
    const D3D12_RANGE no_read{0, 0}, word_range{0, sizeof(copy_word)};
    auto source = d3d12_buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto destination = d3d12_buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    void *mapped = nullptr;
    check_hr(source->Map(0, &no_read, &mapped), "Map D3D12 upload");
    std::memcpy(mapped, &copy_word, sizeof(copy_word));
    source->Unmap(0, &word_range);

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    check_hr(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)), "Create D3D12 command allocator");
    check_hr(device->CreateCommandList(0, desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "Create D3D12 command list");
    list->CopyBufferRegion(destination.Get(), 0, source.Get(), 0, sizeof(copy_word));
    check_hr(list->Close(), "Close D3D12 command list");
    Event submitted, complete;
    check_hr(completion->SetEventOnCompletion(1, complete.handle), "Register D3D12 completion event");

    venus.submit(true);
    const LONG signal_result = signal(venus.queue, imported, 1);
    print_nt_status("Queue Venus GPU signal to shared D3D12 fence", signal_result);
    HRESULT wait_result = E_FAIL, completion_result = E_FAIL;
    std::jthread consumer([&] {
        if (signal_result == 0) {
            wait_result = queue->Wait(shared_fence.Get(), 1);
            if (SUCCEEDED(wait_result)) {
                ID3D12CommandList *lists[] = {list.Get()};
                queue->ExecuteCommandLists(1, lists);
                completion_result = queue->Signal(completion.Get(), 1);
            }
        }
        SetEvent(submitted.handle);
    });
    const DWORD submitted_before_release = WaitForSingleObject(submitted.handle, 150);
    const DWORD early_wait = WaitForSingleObject(complete.handle,
                                                 submitted_before_release == WAIT_OBJECT_0 ? 150 : 0);
    const uint64_t early_value = shared_fence->GetCompletedValue();
    std::printf("Held: shared value=%llu consumer submission=%lu completion=%lu\n",
                static_cast<unsigned long long>(early_value), submitted_before_release, early_wait);
    venus.unblock();
    consumer.join();

    require(signal_result == 0, "Venus GPU signal submission failed");
    check_hr(wait_result, "Queue D3D12 wait on shared fence");
    check_hr(completion_result, "Queue D3D12 signal after dependent copy");
    const DWORD final_wait = WaitForSingleObject(complete.handle, 3000);
    std::printf("Released: shared value=%llu dependent wait=%lu\n",
                static_cast<unsigned long long>(shared_fence->GetCompletedValue()), final_wait);
    require(submitted_before_release == WAIT_OBJECT_0, "D3D12 submission itself waited for producer release");
    require(early_wait == WAIT_TIMEOUT && early_value == 0, "D3D12 completion escaped the held Venus producer");
    require(final_wait == WAIT_OBJECT_0 && shared_fence->GetCompletedValue() == 1 &&
            completion->GetCompletedValue() == 1, "D3D12 completion did not follow producer release");
    venus.confirm();
    check_hr(destination->Map(0, &word_range, &mapped), "Map D3D12 readback");
    uint32_t actual = 0;
    std::memcpy(&actual, mapped, sizeof(actual));
    destination->Unmap(0, &no_read);
    require(actual == copy_word, "dependent D3D12 copy returned the wrong word");
    require(close(venus.queue, imported) == 0, "could not close the Venus fence handle");
    venus.close();
    std::puts("PASS: a private Venus GPU signal ordered a dependent D3D12 queue through a shared NT fence.");
    return 0;
}

int direct_publish_check(HMODULE dll, PFN_vkGetInstanceProcAddr loader, Marker marker)
{
    const auto create = function<CreateSharedFence>(GetProcAddress(dll, "vgpuProbeCreateSharedFence"),
                                                    "create shared fence entry point");
    const auto open = function<OpenQueueFence>(VENUS_EXPORT(dll, "vgpuVenusOpenQueueFence", 12),
                                               "open queue fence entry point");
    const auto close = function<CloseQueueFence>(VENUS_EXPORT(dll, "vgpuVenusCloseQueueFence", 8),
                                                 "close queue fence entry point");
    const auto signal = function<SignalQueueFence>(VENUS_EXPORT(dll, "vgpuVenusSignalQueueFence", 16),
                                                   "signal queue fence entry point");
    const auto wait = function<WaitSharedFence>(GetProcAddress(dll, "vgpuProbeWaitSharedFence"),
                                                "wait shared fence entry point");
    const auto gpu_wait = function<WaitSharedFence>(GetProcAddress(dll, "vgpuProbeWaitSharedFenceFromGpu"),
                                                    "GPU wait shared fence entry point");
    const auto control = function<Gate>(GetProcAddress(dll, "vgpuProbeQueueGate"), "idle fence entry point");
    const auto stats = function<DirectStats>(GetProcAddress(dll, "vgpuProbeDirectStats"),
                                             "direct stats entry point");
    Context a(loader), b(loader), independent(loader);
    Event published, consumer_done, independent_queued, independent_done, independent_gpu_done, wake;

    uint32_t consumer_fence = 0, producer_fence = 0;
    HANDLE shared = nullptr;
    const volatile uint64_t *address = nullptr;
    uint64_t expected = 0;
    const LONG created = create(b.queue, &consumer_fence, &shared, &address, &expected);
    std::printf("Create and share monitored fence: 0x%08lx\n", created);
    require(created == 0 && consumer_fence && shared && address && expected, "could not create a shared fence");
    const LONG opened = open(a.queue, shared, &producer_fence);
    CloseHandle(shared);
    std::printf("Open producer fence: 0x%08lx\n", opened);
    require(opened == 0 && producer_fence, "could not open the fence on the producer device");

    std::array<uint64_t, 8> before{}, held{}, after{};
    require(stats(a.queue, before.data()) == 0, "could not read initial KMD counters");
    a.submit(true);
    const LONG signal_status = signal(a.queue, producer_fence, expected);
    const LONG queued = signal_status == 0 ? wait(b.queue, consumer_fence, expected, published.handle) : signal_status;
    std::printf("GPU signal: 0x%08lx, CPU wait registration: 0x%08lx\n", signal_status, queued);
    const LONG consumer_status = queued == 0
        ? gpu_wait(b.queue, consumer_fence, expected, consumer_done.handle) : queued;
    std::printf("Queue consumer GPU wait and trailing signal: 0x%08lx\n", consumer_status);

    LONG independent_status = -1;
    std::atomic<VkResult> independent_gpu_result{VK_NOT_READY};
    std::atomic<uint32_t> independent_word{0};
    std::exception_ptr independent_error;
    std::jthread independent_submit([&] {
        try {
            independent.submit(false);
            LONG unused_arm = -1, unused_submit = -1;
            independent_status = control(independent.queue, independent.queue, independent_done.handle,
                                         &unused_arm, &unused_submit);
            SetEvent(independent_queued.handle);
            const VkResult result = independent.wait_for_gpu(250000000ULL);
            if (result == VK_SUCCESS)
                independent_word = independent.readback();
            independent_gpu_result = result;
        } catch (...) {
            independent_error = std::current_exception();
        }
        SetEvent(independent_gpu_done.handle);
    });
    const HANDLE independent_events[] = {independent_done.handle, independent_gpu_done.handle};
    WaitForMultipleObjects(2, independent_events, TRUE, 250);
    const DWORD submitted_before = WaitForSingleObject(independent_queued.handle, 0);
    const DWORD independent_before = WaitForSingleObject(independent_done.handle, 0);
    const DWORD gpu_checked_before = WaitForSingleObject(independent_gpu_done.handle, 0);
    const VkResult independent_gpu_before = gpu_checked_before == WAIT_OBJECT_0
        ? independent_gpu_result.load() : VK_NOT_READY;
    const uint32_t independent_word_before = independent_gpu_before == VK_SUCCESS ? independent_word.load() : 0;
    const DWORD consumer_before = WaitForSingleObject(consumer_done.handle, 0);
    const DWORD early_wait = WaitForSingleObject(published.handle, 0);
    std::printf("Held: consumer=%lu independent queued=%lu WDDM=%lu Vulkan fence=%d readback=0x%08x\n",
                consumer_before, submitted_before, independent_before, independent_gpu_before,
                independent_word_before);
    const uint64_t early_value = address ? *address : 0;
    const VkResult early_gpu = a.fence_status();
    const LONG held_stats = stats(a.queue, held.data());
    std::printf("Held: wait=%lu value=0x%llx GPU fence=%d marker retirements=%llu\n",
                early_wait, static_cast<unsigned long long>(early_value), early_gpu,
                static_cast<unsigned long long>(held[0] - before[0]));

    a.unblock();
    const DWORD ordinary_wait = queued == 0 ? WaitForSingleObject(published.handle, 200) : WAIT_FAILED;
    const DWORD ordinary_consumer = WaitForSingleObject(consumer_done.handle, 0);
    std::printf("Ordinary release: producer=%lu consumer=%lu\n", ordinary_wait, ordinary_consumer);
    const LONG wake_status = ordinary_wait == WAIT_TIMEOUT ? arm(marker, a, wake, "A direct wake") : 0;
    const DWORD final_wait = queued == 0 ? WaitForSingleObject(published.handle, 1500) : WAIT_FAILED;
    const DWORD consumer_after = consumer_status == 0 ? WaitForSingleObject(consumer_done.handle, 1500) : WAIT_FAILED;
    independent_submit.join();
    if (independent_error)
        std::rethrow_exception(independent_error);
    const DWORD independent_after = independent_status == 0
        ? WaitForSingleObject(independent_done.handle, 1500) : WAIT_FAILED;
    std::printf("Released: consumer=%lu independent WDDM=%lu Vulkan wait result=%d\n",
                consumer_after, independent_after, independent_gpu_result.load());
    const uint64_t final_value = address ? *address : 0;
    std::printf("Released: wait=%lu value=0x%llx expected=0x%llx\n", final_wait,
                static_cast<unsigned long long>(final_value), static_cast<unsigned long long>(expected));
    const LONG final_stats = stats(a.queue, after.data());
    std::printf("KMD deltas: marker_retirements=%llu paging_signals=%llu paging_writes=%llu\n",
                static_cast<unsigned long long>(after[0] - before[0]),
                static_cast<unsigned long long>(after[1] - before[1]),
                static_cast<unsigned long long>(after[2] - before[2]));

    std::printf("KMD dispatch behind marker, held/total: admitted=%llu/%llu blocked=%llu/%llu\n",
                static_cast<unsigned long long>(held[3] - before[3]),
                static_cast<unsigned long long>(after[3] - before[3]),
                static_cast<unsigned long long>(held[4] - before[4]),
                static_cast<unsigned long long>(after[4] - before[4]));

    std::printf("KMD CPU semaphore wakes=%llu\n", static_cast<unsigned long long>(after[5] - before[5]));

    std::printf("KMD dedicated marker-node retirements=%llu\n",
                static_cast<unsigned long long>(after[6] - before[6]));

    require(queued == 0, "could not queue the monitored fence signal");
    require(consumer_status == 0, "could not queue the consumer GPU wait");
    require(independent_status == 0, "could not queue the independent WDDM signal");
    require(consumer_before == WAIT_TIMEOUT, "the consumer passed the wait before producer release");
    require(consumer_after == WAIT_OBJECT_0, "the consumer GPU wait did not complete after release");
    require(independent_after == WAIT_OBJECT_0, "the independent WDDM signal did not complete after release");
    require(wake_status == 0, "could not send the direct wake");
    require(held_stats == 0 && final_stats == 0, "could not read the KMD counters");
    require(early_wait == WAIT_TIMEOUT && early_value < expected && early_gpu == VK_NOT_READY &&
            held[0] == before[0] && held[2] == before[2],
            "a completion escaped the held producer");
    require(final_wait == WAIT_OBJECT_0 && final_value == expected,
            "monitored fence did not reach the expected value after release");
    require(after[0] == before[0] + 1, "the marker DMA did not retire exactly once");
    if (after[7])
        require(after[6] == before[6] + 1, "the marker did not retire on the dedicated node");
    a.confirm();
    independent.confirm();
    const LONG producer_closed = close(a.queue, producer_fence);
    const LONG consumer_closed = close(b.queue, consumer_fence);
    require(producer_closed == 0 && consumer_closed == 0, "could not close the monitored fence handles");
    independent.close();
    b.close();
    a.close();
    std::puts("PASS: the consumer GPU wait held until the producer completed.");
    if (independent_gpu_before == VK_SUCCESS)
        require(independent_word_before == gpu_word, "independent Vulkan fence signaled before the GPU write");
    const bool gpu_progress = independent_gpu_before == VK_SUCCESS;
    const bool wddm_progress = independent_before == WAIT_OBJECT_0;
    if (gpu_progress)
        std::puts("PASS: independent GPU readback completed while the producer was held.");
    else
        std::puts("BLOCKED: independent GPU readback did not complete while the producer was held.");
    if (wddm_progress)
        std::puts("PASS: independent WDDM signal completed while the producer was held.");
    else
        std::puts("BLOCKED: independent WDDM signal did not complete while the producer was held.");
    if (ordinary_wait == WAIT_TIMEOUT)
        std::puts("BLOCKED: ordinary producer release needed the out-of-band wake.");

    if (after[1] == before[1] || after[2] == before[2])
        std::puts("KMD attribution: no matching paging signal and write were observed.");
    else
        std::puts("KMD attribution: matching paging signal and write observed.");
    return gpu_progress && wddm_progress && ordinary_wait == WAIT_OBJECT_0 ? 0 : 2;
}

void same_node_gate_check(HMODULE dll, PFN_vkGetInstanceProcAddr loader, Marker marker,
                          bool trailing_signal, bool peer_first)
{
    const auto gate = function<Gate>(GetProcAddress(dll, "vgpuProbeQueueGate"), "WDDM gate entry point");
    const auto stats = function<DirectStats>(GetProcAddress(dll, "vgpuProbeContextGateStats"), "context gate counters");
    using TransportKick = LONG (WINAPI *)(VkQueue);
    const auto kick = function<TransportKick>(GetProcAddress(dll, "vgpuProbeTransportKick"), "Venus transport kick");
    Context producer(loader), gated(loader), independent(loader);
    Event head, gate_done, wake;
    uint64_t before[7]{}, held[7]{}, after[7]{};
    require(stats(independent.queue, before) == 0, "read initial context gate counters");
    std::printf("Gate control: trailing WDDM signal=%d peer submitted first=%d\n", trailing_signal, peer_first);
    producer.submit(true);
    LONG armed = -1, submitted = -1;
    bool released = false;
    try {
        require(arm(marker, producer, head, "Held host work") == 0, "arm held host marker");
        const LONG status = gate(producer.queue, gated.queue, trailing_signal ? gate_done.handle : nullptr,
                                 &armed, &submitted);
        std::printf("WDDM gate: arm=0x%08lx submit=0x%08lx status=0x%08lx\n",
                    static_cast<unsigned long>(armed), static_cast<unsigned long>(submitted),
                    static_cast<unsigned long>(status));
        require(status == 0, "submit node gate");
        const auto deadline = GetTickCount64() + 200;
        do {
            require(stats(independent.queue, held) == 0, "read parked gate count");
            if (held[0] > before[0])
                break;
            Sleep(1);
        } while (GetTickCount64() < deadline);
        require(held[0] > before[0], "the guard did not reach a parked context state");

        const auto issue = [&](Context &context) {
            context.submit(false);
            require(kick(context.queue) == 0, "queue tagged WDDM transport");
        };
        issue(peer_first ? independent : gated);
        issue(peer_first ? gated : independent);
        const VkResult cross = independent.wait_for_gpu(150000000);
        const bool cross_data = cross == VK_SUCCESS && independent.readback() == gpu_word;
        const VkResult same = gated.fence_status();
        const DWORD gate_before_release = WaitForSingleObject(gate_done.handle, 0);
        const DWORD host_before_release = WaitForSingleObject(head.handle, 0);
        require(stats(independent.queue, held) == 0, "read context gate admission counters");
        std::printf("During hold: independent Vulkan=%d correct=%d gated Vulkan=%d WDDM gate=%lu host=%lu\n",
                    cross, cross_data, same, gate_before_release, host_before_release);
        std::printf("KMD context gate deltas: parked=%llu admitted=%llu same-context blocked=%llu\n",
                    static_cast<unsigned long long>(held[0] - before[0]),
                    static_cast<unsigned long long>(held[1] - before[1]),
                    static_cast<unsigned long long>(held[2] - before[2]));
        std::printf("KMD while held: rejected window=%llu body=%llu probe kicks submitted=%llu dispatched=%llu\n",
                    static_cast<unsigned long long>(held[3] - before[3]),
                    static_cast<unsigned long long>(held[4] - before[4]),
                    static_cast<unsigned long long>(held[5] - before[5]),
                    static_cast<unsigned long long>(held[6] - before[6]));
        producer.unblock();
        released = true;
        require(arm(marker, producer, wake, "Producer release wake") == 0, "wake producer after normal release");
        producer.confirm();
        gated.confirm();
        independent.confirm();
        if (!trailing_signal)
            require(gate(gated.queue, gated.queue, gate_done.handle, &armed, &submitted) == 0,
                    "queue gated context fence after release");
        require(WaitForSingleObject(gate_done.handle, 2000) == WAIT_OBJECT_0, "gate did not retire");
        require(stats(independent.queue, after) == 0, "read final probe kick counters");
        std::printf("KMD after release: probe kicks submitted=%llu dispatched=%llu\n",
                    static_cast<unsigned long long>(after[5] - before[5]),
                    static_cast<unsigned long long>(after[6] - before[6]));
        require(cross_data && held[6] > before[6] && same == VK_NOT_READY && gate_before_release == WAIT_TIMEOUT &&
                host_before_release == WAIT_TIMEOUT && held[1] > before[1],
                "same-node transport admission or context ordering did not match");
    } catch (...) {
        if (!released) {
            producer.unblock();
            arm(marker, producer, wake, "Producer cleanup wake");
        }
        throw;
    }
    independent.close();
    gated.close();
    producer.close();
    std::puts("PASS: a different context completed its transport while the gated context stayed ordered.");
}

void scheduler_wait_check(HMODULE dll, PFN_vkGetInstanceProcAddr loader, Marker marker)
{
    const auto wait = function<SchedulerWait>(GetProcAddress(dll, "vgpuProbeSchedulerWait"),
                                              "scheduler wait entry point");
    const auto control = function<Gate>(GetProcAddress(dll, "vgpuProbeQueueGate"), "idle fence entry point");
    Context producer(loader), consumer(loader), independent(loader);
    Event ready, producer_done, consumer_done, independent_done;
    producer.submit(true);
    const LONG producer_status = arm(marker, producer, producer_done, "Held producer");
    if (producer_status != 0) {
        producer.unblock();
        throw std::runtime_error("could not arm producer marker");
    }

    LONG bridge_status = -1;
    std::jthread bridge([&] {
        bridge_status = wait(consumer.queue, ready.handle, producer_done.handle, consumer_done.handle);
    });

    const DWORD wait_ready = WaitForSingleObject(ready.handle, 500);
    DWORD independent_before = WAIT_FAILED;
    LONG independent_status = -1;
    VkResult independent_gpu = VK_NOT_READY;
    if (wait_ready == WAIT_OBJECT_0) {
        independent.submit(false);
        LONG unused_arm = -1, unused_submit = -1;
        independent_status = control(independent.queue, independent.queue, independent_done.handle,
                                     &unused_arm, &unused_submit);
        if (independent_status == 0)
            independent_before = WaitForSingleObject(independent_done.handle, 250);
        independent_gpu = independent.wait_for_gpu(250000000ULL);
    }
    const DWORD producer_before = WaitForSingleObject(producer_done.handle, 0);
    const DWORD consumer_before = WaitForSingleObject(consumer_done.handle, 0);
    std::printf("Before ordinary release: ready=%lu producer=%lu consumer=%lu "
                "independent WDDM=%lu independent Vulkan=%d status=0x%08lx\n",
                wait_ready, producer_before, consumer_before, independent_before,
                independent_gpu, independent_status);

    const auto start = GetTickCount64();
    producer.unblock();
    const DWORD producer_after = WaitForSingleObject(producer_done.handle, 500);
    const DWORD consumer_after = WaitForSingleObject(consumer_done.handle, 500);
    const auto elapsed = GetTickCount64() - start;
    bridge.join();
    std::printf("After ordinary release: producer=%lu consumer=%lu bridge=0x%08lx elapsed=%llu ms\n",
                producer_after, consumer_after, bridge_status, static_cast<unsigned long long>(elapsed));

    require(wait_ready == WAIT_OBJECT_0, "could not queue the Windows context wait");
    require(producer_before == WAIT_TIMEOUT && consumer_before == WAIT_TIMEOUT,
            "producer or consumer fence fired before release");
    require(independent_status == 0 && independent_before == WAIT_OBJECT_0 && independent_gpu == VK_SUCCESS,
            "independent queue did not finish while the consumer waited");
    require(producer_after == WAIT_OBJECT_0 && consumer_after == WAIT_OBJECT_0 && bridge_status == 0,
            "normal release did not complete the Windows context wait");
    producer.confirm();
    independent.confirm();
    independent.close();
    consumer.close();
    producer.close();
    std::puts("PASS: The Windows scheduler held only the dependent context.");
}

std::optional<ULONG> current_thread_switches()
{
    using QuerySystem = NTSTATUS (NTAPI *)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    const auto address = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    if (!address)
        return std::nullopt;
    const auto query = function<QuerySystem>(address, "NtQuerySystemInformation");
    std::vector<unsigned char> buffer(256 * 1024);
    ULONG needed = 0;
    NTSTATUS status;
    while ((status = query(SystemProcessInformation, buffer.data(), buffer.size(), &needed)) ==
           static_cast<NTSTATUS>(0xc0000004)) {
        if (needed > 64 * 1024 * 1024 || buffer.size() >= 64 * 1024 * 1024)
            return std::nullopt;
        buffer.resize(std::max<size_t>(needed, buffer.size() * 2));
    }
    if (status < 0)
        return std::nullopt;
    size_t offset = 0;
    while (offset + sizeof(SYSTEM_PROCESS_INFORMATION) <= needed) {
        const auto *process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION *>(buffer.data() + offset);
        const ULONG entry_size = process->NextEntryOffset ? process->NextEntryOffset : needed - offset;
        if (entry_size < sizeof(*process) || entry_size > needed - offset)
            break;
        if (reinterpret_cast<ULONG_PTR>(process->UniqueProcessId) == GetCurrentProcessId()) {
            const auto *threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION *>(process + 1);
            if (process->NumberOfThreads > (entry_size - sizeof(*process)) / sizeof(*threads))
                break;
            for (ULONG i = 0; i < process->NumberOfThreads; ++i) {
                if (reinterpret_cast<ULONG_PTR>(threads[i].ClientId.UniqueThread) == GetCurrentThreadId())
                    return threads[i].Reserved3; // ContextSwitches in the SystemProcessInformation layout.
            }
            break;
        }
        if (!process->NextEntryOffset)
            break;
        offset += entry_size;
    }
    return std::nullopt;
}

void ordinary_fence_gate(PFN_vkGetInstanceProcAddr loader, const wchar_t *profile)
{
    using Clock = std::chrono::steady_clock;
    using Microseconds = std::chrono::duration<double, std::micro>;
    const bool idle = std::wcscmp(profile, L"idle") == 0;
    const bool transfer = std::wcscmp(profile, L"transfer") == 0;
    require(idle || transfer || std::wcscmp(profile, L"paced") == 0, "unknown gate profile");
    Context context(loader, false, false, false, transfer ? 32 * 1024 * 1024 : sizeof(uint32_t));
    OwnedHandle pacing(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_MODIFY_STATE | SYNCHRONIZE));
    require(pacing.value != nullptr, "create high-resolution pacing timer");
    const auto wait_until = [&](Clock::time_point target) {
        const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(target - Clock::now());
        if (delay.count() <= 0)
            return;
        LARGE_INTEGER due;
        due.QuadPart = -std::max<int64_t>(1, delay.count() / 100);
        require(SetWaitableTimer(pacing.value, &due, 0, nullptr, nullptr, FALSE), "arm pacing timer");
        require(WaitForSingleObject(pacing.value, 4000) == WAIT_OBJECT_0, "wait for pacing timer");
    };
    constexpr auto period = std::chrono::nanoseconds(1000000000 / 120);
    constexpr size_t frames_per_paced_run = 240;

    for (unsigned i = 0; i < 48; ++i) {
        context.submit(false);
        context.confirm();
        context.reset_submission();
    }
    std::vector<double> wait_times, submit_times;
    wait_times.reserve(8192);
    submit_times.reserve(8192);
    ULONG64 before, after;
    const auto switches_before = current_thread_switches();
    require(QueryProcessCycleTime(GetCurrentProcess(), &before), "query gate start CPU cycles");
    const auto start = Clock::now();
    do {
        if (idle) {
            wait_until(start + std::chrono::seconds(2));
            break;
        }
        const auto submit_start = Clock::now();
        context.submit(false);
        const auto wait_start = Clock::now();
        check(context.wait_for_gpu(2000000000), "wait for ordinary Vulkan fence");
        const auto end = Clock::now();
        require(context.readback() == gpu_word, "ordinary Vulkan fill readback failed");
        context.reset_submission();
        submit_times.push_back(Microseconds(wait_start - submit_start).count());
        wait_times.push_back(Microseconds(end - wait_start).count());
        if (!transfer)
            wait_until(start + period * wait_times.size());
    } while (transfer ? Clock::now() - start < std::chrono::seconds(2) :
                        wait_times.size() < frames_per_paced_run);
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    require(QueryProcessCycleTime(GetCurrentProcess(), &after), "query gate end CPU cycles");
    const auto switches_after = current_thread_switches();
    const auto p99 = [](std::vector<double> &times) {
        if (times.empty())
            return 0.0;
        std::sort(times.begin(), times.end());
        return times[(times.size() * 99 + 99) / 100 - 1];
    };
    const double switches_per_s = switches_before && switches_after ?
        static_cast<ULONG>(*switches_after - *switches_before) / seconds : -1.0;
    std::printf("Gate profile=%ls frames=%zu fps=%.3f cycles_per_s=%.0f cycles_per_frame=%.0f "
                "wait_p99_us=%.1f submit_p99_us=%.1f waiter_switches_per_s=%.1f\n",
                profile, wait_times.size(), wait_times.size() / seconds, (after - before) / seconds,
                wait_times.empty() ? 0.0 : static_cast<double>(after - before) / wait_times.size(),
                p99(wait_times), p99(submit_times), switches_per_s);
    context.close();
}

void submit_guard_timing(PFN_vkGetInstanceProcAddr loader, bool verify)
{
    constexpr unsigned blocks = 5;
    constexpr unsigned warm_rounds = 48;
    OwnedHandle pacing(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_MODIFY_STATE | SYNCHRONIZE));
    require(pacing.value != nullptr, "could not create the high-resolution pacing timer");

    for (const bool submit2 : {false, true}) {
        SubmitTimingRun run;
        run.warm.reserve(verify ? 7 : blocks * warm_rounds);
        for (unsigned i = 0; i < (verify ? 1u : blocks); ++i) {
            Context context(loader, false, submit2);
            context.time_submit_guard(submit2, verify, verify ? 7 : warm_rounds, pacing.value, run);
            context.close();
        }

        const auto report = [](const char *name, const std::vector<SubmitTiming> &samples) {
            const auto metric = [&](const char *label, double SubmitTiming::*member) {
                std::vector<double> values;
                for (const auto &sample : samples)
                    values.push_back(sample.*member);
                std::sort(values.begin(), values.end());
                const auto percentile = [&](size_t p) {
                    return values[(values.size() * p + 99) / 100 - 1];
                };
                if (values.size() < 10) {
                    std::printf("  %s: min=%.1f median=%.1f max=%.1f us\n",
                                label, values.front(), percentile(50), values.back());
                } else {
                    std::printf("  %s: p50=%.1f p90=%.1f p99=%.1f max=%.1f us\n",
                                label, percentile(50), percentile(90), percentile(99), values.back());
                }
            };

            std::printf("%s: samples=%zu\n", name, samples.size());
            metric("A vkQueueSubmit", &SubmitTiming::predecessor_submit_us);
            metric("B successor submit", &SubmitTiming::successor_submit_us);
            metric("C tail vkQueueSubmit", &SubmitTiming::tail_submit_us);
            metric("A release to fence return", &SubmitTiming::predecessor_release_us);
            metric("B release to both fence returns", &SubmitTiming::successor_release_us);
        };

        std::printf("Successor API: %s\n", submit2 ? "vkQueueSubmit2" : "vkQueueSubmit");
        report("First submit on a fresh queue", run.cold);
        report("Repeated submits", run.warm);
        std::printf("Repeated cycles per round: %.0f, actual rounds/s: %.1f, missed 120 Hz deadlines: %u of %zu\n",
                    static_cast<double>(run.warm_cycles) / run.warm.size(),
                    run.warm.size() / run.warm_seconds, run.missed_deadlines, run.warm.size());
    }
    std::puts("PASS: submit guard timing workload completed");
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
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(print_unhandled_exception);
    try {
        if (argc == 3 && !std::wcscmp(argv[1], L"--graphics-modules")) {
            const DWORD pid = std::wcstoul(argv[2], nullptr, 10);
            require(pid != 0, "invalid renderer PID");
            const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
            require(snapshot != INVALID_HANDLE_VALUE, "could not enumerate renderer modules");
            OwnedHandle modules(snapshot);
            MODULEENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            require(Module32FirstW(modules.value, &entry), "renderer module list was unavailable");
            do {
                if (!_wcsicmp(entry.szModule, L"d3d11.dll") || !_wcsicmp(entry.szModule, L"dxgi.dll") ||
                    !_wcsicmp(entry.szModule, L"vulkan-1.dll") || !_wcsicmp(entry.szModule, L"vulkan_virtio.dll") ||
                    !_wcsicmp(entry.szModule, L"vulkan_virtio32.dll"))
                    std::printf("%ls=%ls\n", entry.szModule, entry.szExePath);
            } while (Module32NextW(modules.value, &entry));
            return 0;
        }
        if (argc == 3 && !std::wcscmp(argv[1], L"--cpu-background")) {
            const unsigned seconds = std::wcstoul(argv[2], nullptr, 10);
            require(seconds > 0 && seconds <= 30, "invalid background workload duration");
            std::vector<std::jthread> workers;
            const DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
            for (DWORD i = 0; i < count; ++i) {
                workers.emplace_back([](std::stop_token stop) {
                    while (!stop.stop_requested())
                        std::atomic_signal_fence(std::memory_order_seq_cst);
                });
            }
            Sleep(seconds * 1000);
            for (auto &worker : workers)
                worker.request_stop();
            return 0;
        }
        const bool ordinary_wait = argc == 2 && !std::wcscmp(argv[1], L"--ordinary-fence-wait");
        const bool wait_before_signal = argc == 2 && !std::wcscmp(argv[1], L"--ordinary-wait-before-signal");
        const bool grouped_recovery = argc == 3 && !std::wcscmp(argv[1], L"--grouped-restart-wait");
        const bool recovery_wait = grouped_recovery ||
            (argc == 3 && !std::wcscmp(argv[1], L"--ordinary-restart-wait"));
        const bool recovery_fresh = argc == 2 && !std::wcscmp(argv[1], L"--ordinary-restart-fresh");
        const bool guard_verify = argc == 2 && !std::wcscmp(argv[1], L"--submit-guard-verify");
        const bool guard_timing = argc == 2 && !std::wcscmp(argv[1], L"--submit-guard-timing");
        const bool wake_boundaries = argc == 2 && !std::wcscmp(argv[1], L"--deferred-wake-boundaries");
        const bool fence_gate = argc == 3 && !std::wcscmp(argv[1], L"--ordinary-fence-gate");
        const bool grouped_waits = argc == 2 && !std::wcscmp(argv[1], L"--grouped-fence-waits");
        if (ordinary_wait || wait_before_signal || recovery_wait || recovery_fresh ||
            guard_timing || guard_verify || wake_boundaries || grouped_waits || fence_gate) {
            const HMODULE vulkan = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            require(vulkan != nullptr, "could not load system Vulkan loader");
            const auto loader = function<PFN_vkGetInstanceProcAddr>(
                GetProcAddress(vulkan, "vkGetInstanceProcAddr"), "vkGetInstanceProcAddr");
            if (fence_gate) {
                ordinary_fence_gate(loader, argv[2]);
            } else if (guard_timing || guard_verify) {
                submit_guard_timing(loader, guard_verify);
            } else if (grouped_waits) {
                for (const uint32_t count : {4u, 72u}) {
                    Context context(loader, false, false, true);
                    context.check_grouped_fence_waits(count, count == 4);
                    context.close();
                }
            } else if (wake_boundaries) {
                Context context(loader, false, true);
                context.check_deferred_wake_boundaries();
                context.close();
            } else if (ordinary_wait) {
                for (const uint32_t count : {4u, 72u}) {
                    Context context(loader);
                    context.bench_fence_waits(count);
                    context.close();
                }
            } else if (wait_before_signal) {
                for (const bool submit2 : {false, true}) {
                    Context context(loader, false, submit2);
                    context.check_wait_before_signal(submit2);
                    context.close();
                }
            } else {
                Context context(loader, false, false, grouped_recovery);
                if (recovery_wait) {
                    OwnedHandle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, argv[2]));
                    require(ready.value != nullptr, "could not open restart readiness event");
                    context.submit(true);
                    VkFence successor = context.submit_successor(false);
                    VkFence tail = context.submit_tail();
                    VkFence second_queue = VK_NULL_HANDLE;
                    if (grouped_recovery) {
                        second_queue = context.create_fence();
                        context.queue_successor(false, 1, second_queue, context.other_queue);
                    }
                    require(context.wait_for_gpu(20000000, second_queue) == VK_TIMEOUT, "Vulkan fence was not held before restart");
                    require(SetEvent(ready.value), "could not report Vulkan restart readiness");
                    const VkResult result = context.wait_for_gpu(30000000000ULL, second_queue);
                    std::printf("Vulkan wait during adapter restart returned %d.\n", result);
                    require(result == VK_ERROR_DEVICE_LOST, "the pending Vulkan wait did not report device loss");
                    context.destroy_fence(successor);
                    context.destroy_fence(tail);
                    if (second_queue)
                        context.destroy_fence(second_queue);
                    context.close();
                    std::puts("PASS: pending Vulkan fence wait and device teardown completed after restart.");
                } else {
                    context.submit(true);
                    require(context.wait_for_gpu(20000000) == VK_TIMEOUT, "fresh Vulkan fence was not held");
                    context.unblock();
                    context.confirm();
                    context.close();
                    std::puts("PASS: a fresh Vulkan device completed its queue and readback after restart.");
                }
            }
            FreeLibrary(vulkan);
            return 0;
        }
        const bool scheduler = argc == 3 && !std::wcscmp(argv[2], L"--scheduler-wait");
        const bool direct = argc == 3 && !std::wcscmp(argv[2], L"--direct-publish");
        if (argc == 2 && !std::wcscmp(argv[1], L"--d3d12-fence"))
            return d3d12_fence_check(FenceCheck::forward);
        if (argc == 2 && !std::wcscmp(argv[1], L"--marker-lateness"))
            return d3d12_fence_check(FenceCheck::marker_lateness);
        if (argc == 2 && !std::wcscmp(argv[1], L"--marker-independence"))
            return d3d12_fence_check(FenceCheck::marker_independence);
        if (argc == 2 && !std::wcscmp(argv[1], L"--marker-process"))
            return d3d12_fence_check(FenceCheck::marker_process_parent);
        if (argc == 5 && !std::wcscmp(argv[1], L"--marker-process-child")) {
            if (GetEnvironmentVariableW(L"VGPU_PHASE1_TEST_DRAIN_RELAY", nullptr, 0))
                require(SetEnvironmentVariableW(L"VGPU_D3D12_DRAIN_FENCE_RELAY", L"1"),
                        "enable the inner drain fence relay in the child");
            wchar_t publication[16]{};
            if (GetEnvironmentVariableW(L"VGPU_PHASE1_CPU_PUBLISH", publication, std::size(publication)) &&
                std::wcscmp(publication, L"drain") == 0)
                require(SetEnvironmentVariableW(L"VGPU_D3D12_SCHEDULER_WAIT", L"0"),
                        "select the synchronous consumer control");
            require(std::freopen("child.out.txt", "w", stdout) &&
                    std::freopen("child.err.txt", "w", stderr), "open child logs");
            std::setvbuf(stdout, nullptr, _IONBF, 0);
            OwnedHandle observed(reinterpret_cast<HANDLE>(std::wcstoull(argv[3], nullptr, 10)));
            OwnedHandle released(reinterpret_cast<HANDLE>(std::wcstoull(argv[4], nullptr, 10)));
            const MarkerProcessEvents control{observed.value, released.value};
            return d3d12_fence_check(FenceCheck::marker_process_child, nullptr, nullptr, &control);
        }
        if (argc == 2 && !std::wcscmp(argv[1], L"--phase1-fence-lifetime"))
            return d3d12_fence_check(FenceCheck::phase1_fence_lifetime);
        if (argc == 2 && !std::wcscmp(argv[1], L"--d3d12-forward-progress"))
            return d3d12_fence_check(FenceCheck::d3d12_forward_progress);
        if (argc == 2 && !std::wcscmp(argv[1], L"--d3d12-to-vulkan"))
            return d3d12_fence_check(FenceCheck::reverse);
        if (argc == 2 && !std::wcscmp(argv[1], L"--public-fence-import"))
            return d3d12_fence_check(FenceCheck::public_import);
        if (argc == 2 && !std::wcscmp(argv[1], L"--public-fence-export"))
            return d3d12_fence_check(FenceCheck::public_export);
        if (argc == 2 && !std::wcscmp(argv[1], L"--cross-process-fence"))
            return d3d12_fence_check(FenceCheck::cross_process);
        if (argc == 4 && !std::wcscmp(argv[1], L"--cancel-bridge"))
            return d3d12_fence_check(FenceCheck::cancel, argv[2], argv[3]);
        if (argc == 4 && !std::wcscmp(argv[1], L"--restart-bridge"))
            return d3d12_fence_check(FenceCheck::restart, argv[2], argv[3]);
        if (argc == 4 && !std::wcscmp(argv[1], L"--restart-public-bridge"))
            return d3d12_fence_check(FenceCheck::public_restart, argv[2], argv[3]);
        if (argc == 5 && !std::wcscmp(argv[1], L"--vulkan-fence-child"))
            return vulkan_fence_child(argv[2], reinterpret_cast<HANDLE>(std::wcstoull(argv[3], nullptr, 10)),
                                      reinterpret_cast<HANDLE>(std::wcstoull(argv[4], nullptr, 10)));
        const bool gate_without_signal = argc == 3 && !std::wcscmp(argv[2], L"--same-node-gate-without-signal");
        const bool gate_peer_first = argc == 3 && !std::wcscmp(argv[2], L"--same-node-gate-peer-first");
        const bool gate_without_signal_peer_first =
            argc == 3 && !std::wcscmp(argv[2], L"--same-node-gate-without-signal-peer-first");
        const bool same_node_gate = (argc == 3 && !std::wcscmp(argv[2], L"--same-node-gate")) ||
                                    gate_without_signal || gate_peer_first || gate_without_signal_peer_first;
        const bool alloc_bench = argc == 3 && !std::wcscmp(argv[2], L"--bench-allocations");
        require(argc == 2 || (argc == 3 && !std::wcscmp(argv[2], L"--gate")) || scheduler || direct || alloc_bench || same_node_gate,
                "usage: Check-RingFence.exe <ICD> [--gate|--scheduler-wait|--direct-publish|--bench-allocations], or Check-RingFence.exe --d3d12-fence|--d3d12-to-vulkan");
        const HMODULE dll = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                             LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(dll != nullptr, "could not load test Venus ICD");
        const auto negotiate = function<PFN_vkNegotiateLoaderICDInterfaceVersion>(
            GetProcAddress(dll, "vk_icdNegotiateLoaderICDInterfaceVersion"), "ICD negotiation export");
        uint32_t version = 5;
        check(negotiate(&version), "ICD negotiation");
        const auto loader = function<PFN_vkGetInstanceProcAddr>(
            GetProcAddress(dll, "vk_icdGetInstanceProcAddr"), "ICD entry point");
        if (alloc_bench) {
            Context context(loader);
            context.bench_allocations();
            context.close();
            return 0;
        }

        const auto marker = function<Marker>(GetProcAddress(dll, "vgpuProbeQueueMarker"), "marker entry point");

        if (same_node_gate) {
            same_node_gate_check(dll, loader, marker, !gate_without_signal && !gate_without_signal_peer_first,
                                 gate_peer_first || gate_without_signal_peer_first);
            return 0;
        }
        if (direct)
            return direct_publish_check(dll, loader, marker);

        if (scheduler) {
            scheduler_wait_check(dll, loader, marker);
            return 0;
        }

        Context a(loader), b(loader);
        Event event_a, event_b;
        Gate gate = nullptr;
        if (argc == 3) {
            gate = function<Gate>(GetProcAddress(dll, "vgpuProbeQueueGate"), "gate entry point");
            Event control;
            LONG unused_arm = -1;
            LONG unused_submit = -1;
            const LONG status = gate(b.queue, b.queue, control.handle, &unused_arm, &unused_submit);
            const DWORD result = status == 0 ? WaitForSingleObject(control.handle, 500) : WAIT_FAILED;
            std::printf("Ungated WDDM fence: status=0x%08lx wait=%lu\n", status, result);
            require(status == 0 && result == WAIT_OBJECT_0, "ungated WDDM fence control failed");
        }
        a.submit(true);
        const LONG arm_a = arm(marker, a, event_a, "A held");
        b.submit(false);
        const LONG arm_b = arm(marker, b, event_b, "B independent");
        const DWORD early_b = WaitForSingleObject(event_b.handle, 250);
        const DWORD early_a = WaitForSingleObject(event_a.handle, 0);
        const VkResult fence_a = a.fence_status();
        const VkResult fence_b = b.fence_status();
        std::printf("Before releasing A: A marker=%lu A Vulkan fence=%d B marker=%lu B Vulkan fence=%d\n",
                    early_a, fence_a, early_b, fence_b);
        Event monitored;
        LONG gate_status = -1;
        DWORD early_monitored = WAIT_FAILED;
        ULONGLONG gate_start = 0;
        if (gate && arm_a == 0) {
            LONG armed = -1;
            LONG submitted = -1;
            gate_start = GetTickCount64();
            gate_status = gate(a.queue, b.queue, monitored.handle, &armed, &submitted);
            std::printf("WDDM gate: arm=0x%08lx submit=0x%08lx signal/wait=0x%08lx\n",
                        armed, submitted, gate_status);
            if (gate_status == 0)
                early_monitored = WaitForSingleObject(monitored.handle, 100);
            std::printf("Before releasing A: B WDDM monitored fence wait=%lu\n", early_monitored);
        }
        const auto release_start = GetTickCount64();
        a.unblock();
        if (gate) {
            require(gate_status == 0, "could not submit the WDDM gate or register the monitored fence");
            const DWORD producer_after_release = WaitForSingleObject(event_a.handle, 80);
            const DWORD consumer_after_release = WaitForSingleObject(monitored.handle, 0);
            std::printf("After ordinary release: A marker=%lu B WDDM fence=%lu elapsed=%llu ms\n",
                        producer_after_release, consumer_after_release,
                        static_cast<unsigned long long>(GetTickCount64() - release_start));

            if (producer_after_release == WAIT_TIMEOUT) {
                Event release;
                const LONG status = arm(marker, a, release, "A direct wake");
                const DWORD producer = WaitForSingleObject(event_a.handle, 250);
                const DWORD consumer = WaitForSingleObject(monitored.handle, 250);
                std::printf("After direct wake: A marker=%lu B WDDM fence=%lu elapsed=%llu ms\n",
                            producer, consumer, static_cast<unsigned long long>(GetTickCount64() - gate_start));
                require(status == 0, "could not send direct wake");
                require(producer == WAIT_OBJECT_0, "direct wake did not complete the producer");
                require(consumer == WAIT_OBJECT_0, "WDDM fence stayed pending after the producer completed");
            } else {
                require(producer_after_release == WAIT_OBJECT_0, "producer marker wait failed");
                const DWORD consumer = WaitForSingleObject(monitored.handle, 500);
                std::printf("B WDDM fence after A completed: wait=%lu\n", consumer);
                require(consumer == WAIT_OBJECT_0, "WDDM fence stayed pending after the producer completed");
            }
            const auto gate_elapsed = GetTickCount64() - gate_start;
            require(early_monitored == WAIT_TIMEOUT, "B's monitored fence did not stay pending behind A");
            require(gate_elapsed < 1000, "could not distinguish completion from the kernel gate deadline");
            std::printf("B WDDM fence signaled %llu ms after arming the gate\n",
                        static_cast<unsigned long long>(gate_elapsed));
        }
        a.confirm();
        b.confirm();

        require(arm_a >= 0 && arm_b >= 0, "marker request failed");
        require(WaitForSingleObject(event_a.handle, 5000) == WAIT_OBJECT_0 &&
                WaitForSingleObject(event_b.handle, 5000) == WAIT_OBJECT_0,
                "marker did not fire after both GPU fills completed");

        LARGE_INTEGER frequency{};
        require(QueryPerformanceFrequency(&frequency), "no high-resolution timer");
        std::array<double, 24> elapsed{};
        Event idle;
        for (double &sample : elapsed) {
            require(ResetEvent(idle.handle), "ResetEvent failed");
            LARGE_INTEGER start{}, finish{};
            QueryPerformanceCounter(&start);
            uint32_t ring = 0, sequence = 0, pending = 0;
            require(marker(a.queue, idle.handle, &ring, &sequence, &pending) >= 0,
                    "idle marker request failed");
            require(WaitForSingleObject(idle.handle, 1000) == WAIT_OBJECT_0, "idle marker timed out");
            QueryPerformanceCounter(&finish);
            sample = (finish.QuadPart - start.QuadPart) * 1e6 / frequency.QuadPart;
        }
        std::sort(elapsed.begin(), elapsed.end());
        std::printf("Idle marker to event: median %.1f us, p95 %.1f us, max %.1f us\n",
                    (elapsed[11] + elapsed[12]) / 2, elapsed[22], elapsed.back());
        b.close();
        a.close();

        require(fence_a == VK_NOT_READY, "inconclusive: A's Vulkan fence was not pending before release");
        require(early_a == WAIT_TIMEOUT, "A marker fired before the producer GPU work could execute");
        if (early_b != WAIT_OBJECT_0 || fence_b != VK_SUCCESS) {
            std::puts("INCONCLUSIVE for independence: B did not finish while A was held.");
            return 2;
        }
        std::puts("PASS: A marker waited for its GPU queue while B completed on another context.");
        if (argc == 3)
            std::puts("PASS: A's completion also released the monitored fence on B's WDDM context.");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
