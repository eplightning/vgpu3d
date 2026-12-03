#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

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
constexpr uint32_t gpu_word = 0x91a2bc35;

#define INSTANCE(name) function<PFN_##name>(get_instance(instance, #name), #name)
#define DEVICE(name) function<PFN_##name>(get_device(device, #name), #name)

struct Context {
    PFN_vkGetInstanceProcAddr get_instance;
    PFN_vkGetDeviceProcAddr get_device = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore release = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped = nullptr;

    explicit Context(PFN_vkGetInstanceProcAddr loader) : get_instance(loader)
    {
        const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr,
                                    "Venus ring fence check", 1, nullptr, 0, VK_API_VERSION_1_2};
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
            properties.pNext = &id;
            INSTANCE(vkGetPhysicalDeviceProperties2)(candidate, &properties);
            if (id.driverID == VK_DRIVER_ID_MESA_VENUS &&
                properties.properties.apiVersion >= VK_API_VERSION_1_2) {
                selected = candidate;
                std::printf("Venus device: %s\n", properties.properties.deviceName);
                break;
            }
        }
        require(selected != VK_NULL_HANDLE, "no Vulkan 1.2 Venus device");

        auto features = info<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        auto timeline = info<VkPhysicalDeviceTimelineSemaphoreFeatures>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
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

        const float priority = 1.0f;
        auto queue_info = info<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        auto device_info = info<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        device_info.pNext = &timeline;
        device_info.queueCreateInfoCount = 1;
        device_info.pQueueCreateInfos = &queue_info;
        check(INSTANCE(vkCreateDevice)(selected, &device_info, nullptr, &device), "vkCreateDevice");
        DEVICE(vkGetDeviceQueue)(device, family, 0, &queue);

        auto fence_info = info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        check(DEVICE(vkCreateFence)(device, &fence_info, nullptr, &fence), "vkCreateFence");
        auto semaphore_type = info<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        semaphore_type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        auto semaphore_info = info<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        semaphore_info.pNext = &semaphore_type;
        check(DEVICE(vkCreateSemaphore)(device, &semaphore_info, nullptr, &release), "vkCreateSemaphore");

        auto buffer_info = info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        buffer_info.size = sizeof(uint32_t);
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(DEVICE(vkCreateBuffer)(device, &buffer_info, nullptr, &buffer), "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        DEVICE(vkGetBufferMemoryRequirements)(device, buffer, &requirements);
        VkPhysicalDeviceMemoryProperties memory_properties{};
        INSTANCE(vkGetPhysicalDeviceMemoryProperties)(selected, &memory_properties);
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
        DEVICE(vkCmdFillBuffer)(commands, buffer, 0, sizeof(uint32_t), gpu_word);
        auto barrier = info<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        DEVICE(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                      0, 1, &barrier, 0, nullptr, 0, nullptr);
        check(DEVICE(vkEndCommandBuffer)(commands), "vkEndCommandBuffer");
    }

    void submit(bool held)
    {
        auto wait_value = info<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        const uint64_t wait_for = 1;
        wait_value.waitSemaphoreValueCount = 1;
        wait_value.pWaitSemaphoreValues = &wait_for;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        auto submission = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        if (held) {
            submission.pNext = &wait_value;
            submission.waitSemaphoreCount = 1;
            submission.pWaitSemaphores = &release;
            submission.pWaitDstStageMask = &stage;
        }
        submission.commandBufferCount = 1;
        submission.pCommandBuffers = &commands;
        check(DEVICE(vkQueueSubmit)(queue, 1, &submission, fence), "vkQueueSubmit");
    }

    void unblock()
    {
        auto signal = info<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
        signal.semaphore = release;
        signal.value = 1;
        check(DEVICE(vkSignalSemaphore)(device, &signal), "vkSignalSemaphore");
    }

    VkResult fence_status()
    {
        return DEVICE(vkGetFenceStatus)(device, fence);
    }

    VkResult wait_for_gpu(uint64_t timeout_ns)
    {
        return DEVICE(vkWaitForFences)(device, 1, &fence, VK_TRUE, timeout_ns);
    }

    void confirm()
    {
        check(wait_for_gpu(5000000000ULL), "vkWaitForFences");
        require(*static_cast<volatile const uint32_t *>(mapped) == gpu_word, "GPU fill value did not arrive");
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

struct Event {
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Event() { require(handle != nullptr, "CreateEvent failed"); }
    ~Event() { CloseHandle(handle); }
};

LONG arm(Marker marker, Context &context, const Event &event, const char *label)
{
    uint32_t ring = 0, sequence = 0, pending = 0;
    const LONG status = marker(context.queue, event.handle, &ring, &sequence, &pending);
    std::printf("%s marker ring=%u seqno=%u decode_pending=%u status=0x%08lx\n",
                label, ring, sequence, pending, static_cast<unsigned long>(status));
    return status;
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

} // namespace

int wmain(int argc, wchar_t **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        const bool scheduler = argc == 3 && !std::wcscmp(argv[2], L"--scheduler-wait");
        require(argc == 2 || (argc == 3 && !std::wcscmp(argv[2], L"--gate")) || scheduler,
                "usage: Check-RingFence.exe <test ICD> [--gate|--scheduler-wait]");
        const HMODULE dll = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                             LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(dll != nullptr, "could not load test Venus ICD");
        const auto negotiate = function<PFN_vkNegotiateLoaderICDInterfaceVersion>(
            GetProcAddress(dll, "vk_icdNegotiateLoaderICDInterfaceVersion"), "ICD negotiation export");
        uint32_t version = 5;
        check(negotiate(&version), "ICD negotiation");
        const auto loader = function<PFN_vkGetInstanceProcAddr>(
            GetProcAddress(dll, "vk_icdGetInstanceProcAddr"), "ICD entry point");
        const auto marker = function<Marker>(GetProcAddress(dll, "vgpuProbeQueueMarker"), "marker entry point");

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
