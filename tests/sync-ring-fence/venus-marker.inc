#include "vn_device.h"
#include "vn_queue.h"
#include "vn_ring.h"
#include "venus-protocol/vn_protocol_driver_transport.h"

__declspec(dllexport) NTSTATUS WINAPI
vgpuProbeQueueMarker(VkQueue handle, HANDLE event, uint32_t *queue_ring,
                     uint32_t *sequence, uint32_t *decode_pending);

NTSTATUS WINAPI
vgpuProbeQueueMarker(VkQueue handle, HANDLE event, uint32_t *queue_ring,
                     uint32_t *sequence, uint32_t *decode_pending)
{
   return vgpuVenusArmQueueFence(handle, event, queue_ring, sequence, decode_pending);
}

__declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
   if (name && !strcmp(name, "vkGetInstanceProcAddr"))
      return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
   /* DXVK's device loader queries this entry point with a null instance. */
   if (name && !strcmp(name, "vkGetDeviceProcAddr"))
      return (PFN_vkVoidFunction)vn_GetDeviceProcAddr;
   return vn_GetInstanceProcAddr(instance, name);
}

__declspec(dllexport) NTSTATUS WINAPI
vgpuProbeQueueGate(VkQueue producer, VkQueue consumer, HANDLE event,
                   NTSTATUS *arm_status, NTSTATUS *submit_status);

NTSTATUS WINAPI
vgpuProbeQueueGate(VkQueue producer, VkQueue consumer, HANDLE event,
                   NTSTATUS *arm_status, NTSTATUS *submit_status)
{
   struct vn_queue *a = vn_queue_from_handle(producer);
   struct vn_queue *b = vn_queue_from_handle(consumer);
   struct vn_device *a_dev = vn_device_from_vk(a->base.vk.base.device);
   struct vn_device *b_dev = vn_device_from_vk(b->base.vk.base.device);
   struct virtgpu *a_gpu = (struct virtgpu *)a_dev->renderer;
   struct virtgpu *b_gpu = (struct virtgpu *)b_dev->renderer;
   if (b_gpu->ddicb || !b_gpu->ctx.virt)
      return STATUS_NOT_SUPPORTED;
   if (a_gpu == b_gpu)
      return virtgpu_ioctl_signal(b_gpu, event);
   if (a_gpu->ddicb || !a->ring_idx)
      return STATUS_NOT_SUPPORTED;
   if (vn_renderer_is_lost(a_dev->renderer) || vn_renderer_is_lost(b_dev->renderer))
      return STATUS_DEVICE_REMOVED;

   VIOGPU_ESCAPE escape = {
      .Type = VIOGPU_ARM_GATE,
      .DataLength = sizeof(escape.GateArm),
      .GateArm.RingIdx = a->ring_idx,
   };
   *arm_status = virtgpu_ioctl_escape(a_gpu, &escape);
   if (!NT_SUCCESS(*arm_status))
      return *arm_status;
   if (!escape.GateArm.Token)
      return STATUS_INVALID_PARAMETER;

   *submit_status = virtgpu_submit_virtual(b_gpu, VIOGPU_CMD_GATE, 0, 0,
                                           &escape.GateArm.Token, sizeof(escape.GateArm.Token));
   if (!NT_SUCCESS(*submit_status))
      return *submit_status;

   /* The event comes from dxgkrnl's monitored fence wait, not the gate callback. */
   return virtgpu_ioctl_signal(b_gpu, event);
}

__declspec(dllexport) NTSTATUS WINAPI
vgpuProbeSchedulerWait(VkQueue consumer, HANDLE ready, HANDLE producer_done, HANDLE consumer_done);

NTSTATUS WINAPI
vgpuProbeSchedulerWait(VkQueue consumer, HANDLE ready, HANDLE producer_done, HANDLE consumer_done)
{
   struct vn_queue *queue = vn_queue_from_handle(consumer);
   struct vn_device *dev = vn_device_from_vk(queue->base.vk.base.device);
   struct virtgpu *gpu = (struct virtgpu *)dev->renderer;
   if (gpu->ddicb || !gpu->ctx.virt)
      return STATUS_NOT_SUPPORTED;

   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   PFND3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait_gpu = (void *)
      GetProcAddress(gdi, "D3DKMTWaitForSynchronizationObjectFromGpu");
   PFND3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal_cpu = (void *)
      GetProcAddress(gdi, "D3DKMTSignalSynchronizationObjectFromCpu");
   if (!wait_gpu || !signal_cpu)
      return STATUS_NOT_SUPPORTED;

   D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create = {
      .hDevice = gpu->d3dkmt.device,
      .Info.Type = D3DDDI_MONITORED_FENCE,
   };
   NTSTATUS status = gpu->d3dkmt.cb.createSynchronizationObject2(&create);
   if (!NT_SUCCESS(status))
      return status;

   const UINT64 value = 1;
   D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {
      .hContext = gpu->ctx.kmt,
      .ObjectCount = 1,
      .ObjectHandleArray = &create.hSyncObject,
      .MonitoredFenceValueArray = &value,
   };
   status = wait_gpu(&wait);
   if (!NT_SUCCESS(status))
      goto finish;

   const NTSTATUS queued = virtgpu_ioctl_signal(gpu, consumer_done);
   SetEvent(ready);

   /* Only the test's bridge thread waits here. The producer and consumer
    * submitters can continue while dxgkrnl holds the dependent context. */
   if (WaitForSingleObject(producer_done, 3000) != WAIT_OBJECT_0)
      return STATUS_TIMEOUT;

   D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
      .hDevice = gpu->d3dkmt.device,
      .ObjectCount = 1,
      .ObjectHandleArray = &create.hSyncObject,
      .FenceValueArray = &value,
   };
   status = signal_cpu(&signal);
   if (!NT_SUCCESS(status))
      return status;
   status = queued;
   if (NT_SUCCESS(status) && WaitForSingleObject(consumer_done, 3000) != WAIT_OBJECT_0)
      return STATUS_TIMEOUT;

finish:
   /* On failure the probe process owns cleanup of any queued dependency. */
   D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = create.hSyncObject };
   const NTSTATUS destroy_status = gpu->d3dkmt.cb.destroySynchronizationObject(&destroy);
   return NT_SUCCESS(status) ? destroy_status : status;
}
