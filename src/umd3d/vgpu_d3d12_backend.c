/*
 * vgpu D3D12 backend glue: the pieces of Triton's D3D12 DDI layer that the
 * upstream Neptune build gets from its wire protocol (host rings, the host's
 * root-signature serializer), answered in-process for the vkd3d-proton device
 * (see npt_d3d12_create_device_internal in vgpu_triton_backend.c).
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <d3d12.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#include "triton12.h"
#include "triton_log.h"
#include "vgpu_blt.h"

typedef struct vgpu_vk_interop vgpu_vk_interop;
typedef struct {
   HRESULT (STDMETHODCALLTYPE *QueryInterface)(vgpu_vk_interop *, REFIID, void **);
   ULONG (STDMETHODCALLTYPE *AddRef)(vgpu_vk_interop *);
   ULONG (STDMETHODCALLTYPE *Release)(vgpu_vk_interop *);
   HRESULT (STDMETHODCALLTYPE *GetDXGIAdapter)(vgpu_vk_interop *, REFIID, void **);
   HRESULT (STDMETHODCALLTYPE *GetInstanceExtensions)(vgpu_vk_interop *, UINT *, const char **);
   HRESULT (STDMETHODCALLTYPE *GetDeviceExtensions)(vgpu_vk_interop *, UINT *, const char **);
   HRESULT (STDMETHODCALLTYPE *GetDeviceFeatures)(vgpu_vk_interop *, const VkPhysicalDeviceFeatures2 **);
   HRESULT (STDMETHODCALLTYPE *GetVulkanHandles)(vgpu_vk_interop *, VkInstance *, VkPhysicalDevice *, VkDevice *);
   HRESULT (STDMETHODCALLTYPE *GetVulkanQueueInfo)(vgpu_vk_interop *, ID3D12CommandQueue *, VkQueue *, UINT32 *);
   void (STDMETHODCALLTYPE *GetVulkanImageLayout)(vgpu_vk_interop *, ID3D12Resource *, D3D12_RESOURCE_STATES, VkImageLayout *);
   HRESULT (STDMETHODCALLTYPE *GetVulkanResourceInfo)(vgpu_vk_interop *, ID3D12Resource *, UINT64 *, UINT64 *);
   HRESULT (STDMETHODCALLTYPE *LockCommandQueue)(vgpu_vk_interop *, ID3D12CommandQueue *);
   HRESULT (STDMETHODCALLTYPE *UnlockCommandQueue)(vgpu_vk_interop *, ID3D12CommandQueue *);
} vgpu_vk_interop_vtbl;

struct vgpu_vk_interop {
   const vgpu_vk_interop_vtbl *lpVtbl;
};

static const GUID vgpu_IID_ID3D12DXVKInteropDevice = {
   0x39da4e09, 0xbd1c, 0x4198, {0x9f, 0xae, 0x86, 0xbb, 0xe3, 0xbe, 0x41, 0xfd},
};

typedef LONG (WINAPI *vgpu_open_queue_fence)(VkQueue, HANDLE, uint32_t *);
typedef LONG (WINAPI *vgpu_close_queue_fence)(VkQueue, uint32_t);
typedef LONG (WINAPI *vgpu_signal_queue_fence)(VkQueue, uint32_t, uint64_t);

typedef HRESULT (WINAPI *vgpu_cancel_fence_event)(ID3D12Fence *, HANDLE);

struct vgpu_scheduler_slot {
   struct vgpu_scheduler_wait *owner;
   PTP_WAIT callback;
   HANDLE event;
   UINT64 value;
   BOOL busy;
};

struct vgpu_scheduler_relay {
   PTRITON12_QUEUE queue;
   vgpu_cancel_fence_event cancel;
   SRWLOCK lock;
   D3DKMT_HANDLE signal_adapter, signal_device, signal_fence;
   PFND3DKMT_CLOSEADAPTER close_adapter;
   PFND3DKMT_DESTROYDEVICE destroy_device;
   PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy_sync;
   PFND3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal_cpu;
   UINT64 armed, published;
   BOOL stopping;
   UINT queued, delivered, busy, failed, abandoned, peak_pending;
   struct vgpu_scheduler_slot slots[8];
};

struct vgpu_scheduler_wait {
   struct vgpu_scheduler_relay *relay;
   vgpu_vk_interop *interop;
   VkQueue queue;
   vgpu_close_queue_fence close;
   vgpu_signal_queue_fence signal;
   D3DKMT_HANDLE consumer_fence;
   uint32_t producer_fence;
   LONG disabled;
   LONG submitted;
   BOOL log;
   BOOL async_present;
};

static HRESULT
vgpuSchedulerRelayPublish(struct vgpu_scheduler_wait *wait, UINT64 value)
{
   struct vgpu_scheduler_relay *relay = wait->relay;
   if (value <= relay->published)
      return S_OK;

   HRESULT hr;
   if (relay->signal_fence) {
      const D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
         .hDevice = relay->signal_device,
         .ObjectCount = 1,
         .ObjectHandleArray = &relay->signal_fence,
         .FenceValueArray = &value,
      };
      const NTSTATUS status = relay->signal_cpu(&signal);
      hr = status >= 0 ? S_OK : HRESULT_FROM_NT(status);
   } else {
      PTRITON12_DEVICE device = relay->queue->pDev;
      const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
         .ObjectCount = 1,
         .ObjectHandleArray = &wait->consumer_fence,
         .FenceValueArray = &value,
      };
      hr = device->KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb(device->hRTDevice.handle, &signal);
   }
   if (SUCCEEDED(hr)) {
      relay->published = value;
      if (++relay->delivered == 1 && wait->log) {
         fputs(relay->signal_fence ?
               "Triton scheduler wait: first inner drain fence relayed from private device\n" :
               "Triton scheduler wait: first inner drain fence relayed\n", stderr);
      }
   } else {
      relay->failed++;
      InterlockedExchange(&wait->disabled, TRUE);
      TR_LOG("12.SchedulerWait: relay signal failed hr=0x%08lx", (unsigned long)hr);
   }
   return hr;
}

static BOOL
vgpuSchedulerRelayLost(struct vgpu_scheduler_wait *wait, UINT64 completed)
{
   struct vgpu_scheduler_relay *relay = wait->relay;
   if (completed != UINT64_MAX &&
       SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(relay->queue->pDev->pDev)))
      return FALSE;

   InterlockedExchange(&wait->disabled, TRUE);
   if (relay->published < relay->armed && SUCCEEDED(vgpuSchedulerRelayPublish(wait, relay->armed)))
      relay->abandoned++;
   return TRUE;
}

static VOID CALLBACK
vgpuSchedulerRelayComplete(PTP_CALLBACK_INSTANCE instance, PVOID data,
                           PTP_WAIT callback, TP_WAIT_RESULT result)
{
   struct vgpu_scheduler_slot *slot = data;
   struct vgpu_scheduler_wait *wait = slot->owner;
   struct vgpu_scheduler_relay *relay = wait->relay;
   ID3D12Fence *fence = relay->queue->pDrainFence;

   AcquireSRWLockExclusive(&relay->lock);
   if (relay->stopping) {
      ReleaseSRWLockExclusive(&relay->lock);
      return;
   }
   const UINT64 completed = ID3D12Fence_GetCompletedValue(fence);
   if (completed != UINT64_MAX && completed >= slot->value) {
      vgpuSchedulerRelayPublish(wait, min(completed, relay->armed));
   } else if (!vgpuSchedulerRelayLost(wait, completed)) {
      /* A stale wake cannot certify completion or free a slot whose event
       * still belongs to an inner-fence registration. */
      HRESULT hr = relay->cancel(fence, slot->event);
      if (SUCCEEDED(hr))
         hr = ID3D12Fence_SetEventOnCompletion(fence, slot->value, slot->event);
      if (SUCCEEDED(hr))
         SetThreadpoolWait(callback, slot->event, NULL);
      else {
         relay->failed++;
         InterlockedExchange(&wait->disabled, TRUE);
         TR_LOG("12.SchedulerWait: rearm failed hr=0x%08lx", (unsigned long)hr);
      }
      ReleaseSRWLockExclusive(&relay->lock);
      return;
   }
   slot->busy = FALSE;
   ReleaseSRWLockExclusive(&relay->lock);
}

void
vgpuSchedulerWaitPrepareDestroy(PTRITON12_QUEUE q)
{
   struct vgpu_scheduler_wait *wait = q->SchedulerWait;
   if (!wait || !wait->relay)
      return;

   struct vgpu_scheduler_relay *relay = wait->relay;
   AcquireSRWLockExclusive(&relay->lock);
   if (relay->published < relay->armed) {
      const UINT64 completed = ID3D12Fence_GetCompletedValue(q->pDrainFence);
      if (!vgpuSchedulerRelayLost(wait, completed))
         vgpuSchedulerRelayPublish(wait, min(completed, relay->armed));
   }
   ReleaseSRWLockExclusive(&relay->lock);
}

static void
vgpuSchedulerRelayDestroy(struct vgpu_scheduler_wait *wait)
{
   struct vgpu_scheduler_relay *relay = wait->relay;
   AcquireSRWLockExclusive(&relay->lock);
   relay->stopping = TRUE;
   for (UINT i = 0; i < ARRAYSIZE(relay->slots); ++i) {
      struct vgpu_scheduler_slot *slot = &relay->slots[i];
      if (slot->callback)
         SetThreadpoolWait(slot->callback, NULL, NULL);
   }
   ReleaseSRWLockExclusive(&relay->lock);
   for (UINT i = 0; i < ARRAYSIZE(relay->slots); ++i) {
      struct vgpu_scheduler_slot *slot = &relay->slots[i];
      if (slot->callback) {
         WaitForThreadpoolWaitCallbacks(slot->callback, TRUE);
         CloseThreadpoolWait(slot->callback);
      }
      if (slot->event) {
         /* A copied HANDLE is still used by vkd3d until retirement or cancellation. */
         const HRESULT hr = relay->cancel(relay->queue->pDrainFence, slot->event);
         if (SUCCEEDED(hr))
            CloseHandle(slot->event);
         else
            TR_LOG("12.SchedulerWait: event cancellation failed hr=0x%08lx", (unsigned long)hr);
      }
   }
   if (relay->signal_fence) {
      const D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = relay->signal_fence };
      const NTSTATUS status = relay->destroy_sync(&destroy);
      if (status < 0)
         TR_LOG("12.SchedulerWait: private fence destroy failed status=0x%08lx", (unsigned long)status);
   }
   if (relay->signal_device) {
      const D3DKMT_DESTROYDEVICE destroy = { .hDevice = relay->signal_device };
      const NTSTATUS status = relay->destroy_device(&destroy);
      if (status < 0)
         TR_LOG("12.SchedulerWait: private device destroy failed status=0x%08lx", (unsigned long)status);
   }
   if (relay->signal_adapter) {
      const D3DKMT_CLOSEADAPTER close = { .hAdapter = relay->signal_adapter };
      const NTSTATUS status = relay->close_adapter(&close);
      if (status < 0)
         TR_LOG("12.SchedulerWait: private adapter close failed status=0x%08lx", (unsigned long)status);
   }
   if (wait->log)
      fprintf(stderr, "Triton scheduler relay: queued=%u published=%u busy=%u failed=%u\n",
              relay->queued, relay->delivered, relay->busy, relay->failed);
   if (wait->log)
      fprintf(stderr, "Triton scheduler relay state: peak_pending=%u abandoned=%u armed=%llu value=%llu\n",
              relay->peak_pending, relay->abandoned, (unsigned long long)relay->armed,
              (unsigned long long)relay->published);
   HeapFree(GetProcessHeap(), 0, relay);
}

static vgpu_cancel_fence_event
vgpuDrainFenceCancelExport(void)
{
#ifdef _WIN64
   HMODULE core = GetModuleHandleW(L"vkd3d_d3d12core.dll");
#else
   HMODULE core = GetModuleHandleW(L"vkd3d32_d3d12core.dll");
#endif
   return core ? (void *)GetProcAddress(core, "vkd3d_vgpu_cancel_fence_event") : NULL;
}

BOOL
vgpuCancelDrainEvent(PTRITON12_QUEUE q, HANDLE event)
{
   vgpu_cancel_fence_event cancel = vgpuDrainFenceCancelExport();
   return cancel && SUCCEEDED(cancel(q->pDrainFence, event));
}

static HRESULT
vgpuSchedulerRelayOpenSignalDevice(struct vgpu_scheduler_wait *wait)
{
   struct vgpu_scheduler_relay *relay = wait->relay;
   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   if (!gdi)
      return E_NOINTERFACE;

   PFND3DKMT_OPENADAPTERFROMLUID open_adapter = (void *)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
   PFND3DKMT_CREATEDEVICE create_device = (void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
   PFND3DKMT_SHAREOBJECTS share = (void *)GetProcAddress(gdi, "D3DKMTShareObjects");
   PFND3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 open_sync = (void *)GetProcAddress(gdi, "D3DKMTOpenSyncObjectFromNtHandle2");
   relay->close_adapter = (void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
   relay->destroy_device = (void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
   relay->destroy_sync = (void *)GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject");
   relay->signal_cpu = (void *)GetProcAddress(gdi, "D3DKMTSignalSynchronizationObjectFromCpu");
   if (!open_adapter || !create_device || !share || !open_sync ||
       !relay->close_adapter || !relay->destroy_device || !relay->destroy_sync || !relay->signal_cpu)
      return E_NOINTERFACE;

   PTRITON12_DEVICE app_device = relay->queue->pDev;
   D3DKMT_OPENADAPTERFROMLUID adapter = { .AdapterLuid = app_device->pAdapter->AdapterLuid };
   const BOOL outer_luid = adapter.AdapterLuid.HighPart || adapter.AdapterLuid.LowPart;
   if (!outer_luid)
      app_device->pDev->lpVtbl->GetAdapterLuid(app_device->pDev, &adapter.AdapterLuid);
   NTSTATUS status = open_adapter(&adapter);
   if (wait->log)
      fprintf(stderr, "Triton scheduler wait: private OpenAdapterFromLuid (%s) status=0x%08lx\n",
              outer_luid ? "outer" : "inner", (unsigned long)status);
   if (status < 0)
      return HRESULT_FROM_NT(status);
   relay->signal_adapter = adapter.hAdapter;

   D3DKMT_CREATEDEVICE device = { .hAdapter = adapter.hAdapter };
   status = create_device(&device);
   if (wait->log)
      fprintf(stderr, "Triton scheduler wait: private CreateDevice status=0x%08lx\n", (unsigned long)status);
   if (status < 0)
      return HRESULT_FROM_NT(status);
   relay->signal_device = device.hDevice;

   HANDLE shared = NULL;
   OBJECT_ATTRIBUTES attributes = { .Length = sizeof(attributes) };
   status = share(1, &wait->consumer_fence, &attributes,
                  STANDARD_RIGHTS_READ | D3DDDI_SYNC_OBJECT_SIGNAL, &shared);
   if (wait->log)
      fprintf(stderr, "Triton scheduler wait: private ShareObjects status=0x%08lx\n", (unsigned long)status);
   if (status < 0)
      return HRESULT_FROM_NT(status);

   /* Present can flush the scheduler while holding the app device resource.
    * Open a separate device-local handle to the same fence for the relay. */
   D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 open = {
      .hNtHandle = shared,
      .hDevice = device.hDevice,
      .Flags.NoWait = 1,
      .MonitoredFence.EngineAffinity = 1,
   };
   status = open_sync(&open);
   if (wait->log)
      fprintf(stderr, "Triton scheduler wait: private OpenSyncObject producer status=0x%08lx\n", (unsigned long)status);
   if (status == STATUS_INVALID_PARAMETER) {
      open = (D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2) {
         .hNtHandle = shared,
         .hDevice = device.hDevice,
         .Flags.NoGPUAccess = 1,
      };
      status = open_sync(&open);
      if (wait->log)
         fprintf(stderr, "Triton scheduler wait: private OpenSyncObject packet-only status=0x%08lx\n",
                 (unsigned long)status);
   }
   CloseHandle(shared);
   if (status < 0)
      return HRESULT_FROM_NT(status);
   relay->signal_fence = open.hSyncObject;
   return S_OK;
}

static BOOL
vgpuSchedulerRelayInit(PTRITON12_QUEUE q, struct vgpu_scheduler_wait *wait, BOOL private_device)
{
   vgpu_cancel_fence_event cancel = vgpuDrainFenceCancelExport();
   PTRITON12_DEVICE device = q->pDev;
   if (!cancel || (!private_device && !device->KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb))
      return FALSE;

   struct vgpu_scheduler_relay *relay = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*relay));
   if (!relay)
      return FALSE;
   wait->relay = relay;
   relay->queue = q;
   relay->cancel = cancel;
   InitializeSRWLock(&relay->lock);
   for (UINT i = 0; i < ARRAYSIZE(relay->slots); ++i) {
      struct vgpu_scheduler_slot *slot = &relay->slots[i];
      slot->owner = wait;
      slot->event = CreateEventW(NULL, FALSE, FALSE, NULL);
      if (!slot->event)
         return FALSE;
      slot->callback = CreateThreadpoolWait(vgpuSchedulerRelayComplete, slot, NULL);
      if (!slot->callback)
         return FALSE;
   }

   D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {
      .Info.Type = D3DDDI_MONITORED_FENCE,
      .Info.Flags.Shared = private_device,
      .Info.Flags.NtSecuritySharing = private_device,
   };
   const HRESULT created = device->KTCallbacks.pfnCreateSynchronizationObject2Cb(device->hRTDevice.handle, &create);
   if (private_device && wait->log)
      fprintf(stderr, "Triton scheduler wait: private consumer fence create hr=0x%08lx\n", (unsigned long)created);
   if (FAILED(created))
      return FALSE;
   wait->consumer_fence = create.hSyncObject;
   if (private_device) {
      const HRESULT hr = vgpuSchedulerRelayOpenSignalDevice(wait);
      if (FAILED(hr)) {
         fprintf(stderr, "Triton scheduler wait: private device setup failed hr=0x%08lx\n", (unsigned long)hr);
         return FALSE;
      }
   }
   return TRUE;
}

static BOOL
vgpuSchedulerRelayArm(struct vgpu_scheduler_wait *wait, UINT64 value)
{
   struct vgpu_scheduler_relay *relay = wait->relay;
   AcquireSRWLockExclusive(&relay->lock);
   if (InterlockedCompareExchange(&wait->disabled, 0, 0)) {
      ReleaseSRWLockExclusive(&relay->lock);
      return FALSE;
   }
   struct vgpu_scheduler_slot *slot = NULL;
   UINT pending = 0;
   for (UINT i = 0; i < ARRAYSIZE(relay->slots); ++i) {
      if (relay->slots[i].busy)
         pending++;
      else if (!slot)
         slot = &relay->slots[i];
   }
   if (!slot) {
      relay->busy++;
      ReleaseSRWLockExclusive(&relay->lock);
      return FALSE;
   }
   const HRESULT hr = ID3D12Fence_SetEventOnCompletion(relay->queue->pDrainFence, value, slot->event);
   if (FAILED(hr)) {
      relay->failed++;
      InterlockedExchange(&wait->disabled, TRUE);
      vgpuSchedulerRelayLost(wait, ID3D12Fence_GetCompletedValue(relay->queue->pDrainFence));
      ReleaseSRWLockExclusive(&relay->lock);
      return FALSE;
   }
   slot->value = value;
   slot->busy = TRUE;
   relay->armed = max(relay->armed, value);
   relay->queued++;
   relay->peak_pending = max(relay->peak_pending, pending + 1);
   SetThreadpoolWait(slot->callback, slot->event, NULL);
   ReleaseSRWLockExclusive(&relay->lock);
   return TRUE;
}

void
vgpuSchedulerWaitDestroy(PTRITON12_QUEUE q)
{
   struct vgpu_scheduler_wait *wait = q->SchedulerWait;
   if (!wait)
      return;

   if (wait->relay)
      vgpuSchedulerRelayDestroy(wait);
   if (wait->producer_fence)
      wait->close(wait->queue, wait->producer_fence);
   if (wait->consumer_fence) {
      PTRITON12_DEVICE device = q->pDev;
      D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = wait->consumer_fence };
      const HRESULT hr = device->KTCallbacks.pfnDestroySynchronizationObjectCb(device->hRTDevice.handle, &destroy);
      if (FAILED(hr))
         TR_LOG("12.SchedulerWait: shared fence destroy failed hr=0x%08lx", (unsigned long)hr);
   }
   if (wait->interop)
      wait->interop->lpVtbl->Release(wait->interop);
   HeapFree(GetProcessHeap(), 0, wait);
   q->SchedulerWait = NULL;
}

static FARPROC
vgpuSchedulerFenceExport(HMODULE module, const char *name, const char *decorated)
{
   FARPROC entry = GetProcAddress(module, name);
   return entry ? entry : GetProcAddress(module, decorated);
}

void
vgpuSchedulerWaitInit(PTRITON12_QUEUE q)
{
   WCHAR option[2];
   PTRITON12_DEVICE device = q->pDev;
   const BOOL disabled = GetEnvironmentVariableW(L"VGPU_D3D12_SCHEDULER_WAIT", option,
                                                 ARRAYSIZE(option)) == 1 && option[0] == L'0';
   if (disabled || !q->hKMContext ||
       !device->KTCallbacks.pfnCreateSynchronizationObject2Cb ||
       !device->KTCallbacks.pfnDestroySynchronizationObjectCb ||
       !device->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb)
      return;

   struct vgpu_scheduler_wait *wait = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*wait));
   if (!wait)
      return;
   q->SchedulerWait = wait;
   wait->log = GetEnvironmentVariableW(L"VGPU_D3D12_SCHEDULER_TIMING", option,
                                       ARRAYSIZE(option)) == 1 && option[0] == L'1';
   wait->async_present = GetEnvironmentVariableW(L"VGPU_D3D12_ASYNC_PRESENT_COPY", option,
                                                 ARRAYSIZE(option)) == 1 && option[0] == L'1';
   const DWORD relay_option = GetEnvironmentVariableW(L"VGPU_D3D12_DRAIN_FENCE_RELAY", option,
                                                      ARRAYSIZE(option));
   const WCHAR mode = relay_option == 1 ? option[0] : 0;
   const BOOL packet_signal = mode == L'0';
   /* Present can hold the app device lock while waiting for a queued fence.
    * Use the private relay for D3D9On12 so it can publish during that wait. */
   const BOOL private_device = mode == L'2' ||
      (!packet_signal && mode != L'1' && GetModuleHandleW(L"d3d9on12.dll") != NULL);
   if (!packet_signal) {
      if (vgpuSchedulerRelayInit(q, wait, private_device))
         return;
      goto unavailable;
   }

   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   PFND3DKMT_SHAREOBJECTS share = gdi ? (void *)GetProcAddress(gdi, "D3DKMTShareObjects") : NULL;
   if (!share)
      goto unavailable;
   if (FAILED(ID3D12Device_QueryInterface(device->pDev, &vgpu_IID_ID3D12DXVKInteropDevice,
                                         (void **)&wait->interop)))
      goto unavailable;

   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice vk_device;
   UINT32 family;
   if (FAILED(wait->interop->lpVtbl->GetVulkanHandles(wait->interop, &instance, &physical, &vk_device)) ||
       FAILED(wait->interop->lpVtbl->GetVulkanQueueInfo(wait->interop, q->pQueue, &wait->queue, &family)))
      goto unavailable;

   HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
   PFN_vkGetInstanceProcAddr gipa = loader ? (void *)GetProcAddress(loader, "vkGetInstanceProcAddr") : NULL;
   PFN_vkGetDeviceProcAddr gdpa = gipa ? (void *)gipa(instance, "vkGetDeviceProcAddr") : NULL;
   PFN_vkVoidFunction submit = gdpa ? gdpa(vk_device, "vkQueueSubmit") : NULL;
   HMODULE icd;
   /* The VkQueue handle is private to the ICD that owns the device. */
   if (!submit || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     (LPCWSTR)submit, &icd))
      goto unavailable;

   vgpu_open_queue_fence open = (void *)vgpuSchedulerFenceExport(
      icd, "vgpuVenusOpenQueueFence", "vgpuVenusOpenQueueFence@12");
   wait->close = (void *)vgpuSchedulerFenceExport(
      icd, "vgpuVenusCloseQueueFence", "vgpuVenusCloseQueueFence@8");
   wait->signal = (void *)vgpuSchedulerFenceExport(
      icd, "vgpuVenusSignalQueueFence", "vgpuVenusSignalQueueFence@16");
   if (!open || !wait->close || !wait->signal)
      goto unavailable;

   /* dxgkrnl owns both device-local handles and the backing fence storage. */
   D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {
      .Info.Type = D3DDDI_MONITORED_FENCE,
      .Info.Flags.Shared = 1,
      .Info.Flags.NtSecuritySharing = 1,
   };
   HRESULT hr = device->KTCallbacks.pfnCreateSynchronizationObject2Cb(device->hRTDevice.handle, &create);
   if (FAILED(hr)) {
      if (wait->log)
         fprintf(stderr, "Triton scheduler wait: create fence failed 0x%08lx\n", (unsigned long)hr);
      goto unavailable;
   }
   wait->consumer_fence = create.hSyncObject;
   HANDLE shared = NULL;
   OBJECT_ATTRIBUTES attributes = { .Length = sizeof(attributes) };
   LONG status = share(1, &wait->consumer_fence, &attributes,
                       STANDARD_RIGHTS_READ | D3DDDI_SYNC_OBJECT_SIGNAL, &shared);
   if (status != 0) {
      if (wait->log)
         fprintf(stderr, "Triton scheduler wait: share fence failed 0x%08lx\n", (unsigned long)status);
      goto unavailable;
   }
   status = open(wait->queue, shared, &wait->producer_fence);
   CloseHandle(shared);
   if (status != 0) {
      if (wait->log)
         fprintf(stderr, "Triton scheduler wait: open producer fence failed 0x%08lx\n", (unsigned long)status);
      goto unavailable;
   }
   return;

unavailable:
   if (wait->log)
      fputs("Triton scheduler wait: shared GPU fence unavailable, using synchronous drain\n", stderr);
   vgpuSchedulerWaitDestroy(q);
}

BOOL
vgpuSchedulerWaitPresentBoundary(PTRITON12_QUEUE q)
{
   return !q->SchedulerWait || !q->SchedulerWait->async_present;
}

BOOL
vgpuSchedulerWaitSubmit(PTRITON12_QUEUE q, UINT64 value)
{
   struct vgpu_scheduler_wait *wait = q->SchedulerWait;
   if (!wait || InterlockedCompareExchange(&wait->disabled, 0, 0))
      return FALSE;

   if (wait->relay) {
      if (!vgpuSchedulerRelayArm(wait, value))
         return FALSE;
   } else {
      vgpu_vk_interop *interop = wait->interop;
      if (FAILED(interop->lpVtbl->LockCommandQueue(interop, q->pQueue)))
         goto unavailable;

      const LONG status = wait->signal(wait->queue, wait->producer_fence, value);
      const HRESULT unlocked = interop->lpVtbl->UnlockCommandQueue(interop, q->pQueue);
      if (status != 0 || FAILED(unlocked))
         goto unavailable;
   }

   PTRITON12_DEVICE device = q->pDev;
   const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU dependency = {
      .hContext = q->hKMContext,
      .ObjectCount = 1,
      .ObjectHandleArray = &wait->consumer_fence,
      .MonitoredFenceValueArray = &value,
   };
   if (FAILED(device->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb(device->hRTDevice.handle,
                                                                         &dependency)))
      goto unavailable;
   if (!wait->relay && wait->log && InterlockedIncrement(&wait->submitted) == 1)
      fputs("Triton scheduler wait: first direct GPU fence queued\n", stderr);
   return TRUE;

unavailable:
   InterlockedExchange(&wait->disabled, TRUE);
   if (wait->log)
      fputs("Triton scheduler wait: GPU signal or wait failed, using synchronous drain\n", stderr);
   return FALSE;
}

struct npt_ring;

/* No wire rings in-process: vkd3d-proton orders its own queues, so the
 * tile-mapping edges Triton keeps across rings have nothing to name. */
struct npt_ring *
npt_com_object_ring_seqno(void *self, UINT32 *out_seqno)
{
   (void)self;
   if (out_seqno)
      *out_seqno = 0;
   return NULL;
}

void
npt_ring_order_after_ring(struct npt_ring *ring, const struct npt_ring *target, UINT32 seqno)
{
   (void)ring;
   (void)target;
   (void)seqno;
}

/* Kernel gate tokens are retired by the Neptune host; the in-process queue
 * gate waits on the drain fence instead (triton12QueueGate). */
BOOL
npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT64 value, UINT64 *kmd_token_out)
{
   (void)fence_wrapper;
   (void)value;
   if (kmd_token_out)
      *kmd_token_out = 0;
   return FALSE;
}

/* vkd3d-proton creates row-major (linear) textures only as buffers. */
BOOL
npt_d3d12_host_takes_row_major_texture(void *device_wrapper)
{
   (void)device_wrapper;
   return FALSE;
}

typedef HRESULT(WINAPI *PFN_SERIALIZE_VERSIONED_VGPU)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **,
                                                      ID3DBlob **);

/* The runtime's own serializer: this UMD always runs inside a process that
 * loaded d3d12.dll. */
HRESULT __stdcall
npt_D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pRootSignature,
                                         ID3DBlob **ppBlob, ID3DBlob **ppErrorBlob)
{
   static PFN_SERIALIZE_VERSIONED_VGPU pfn;
   if (!pfn) {
      HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
      if (!d3d12)
         d3d12 = LoadLibraryW(L"d3d12.dll");
      if (d3d12)
         pfn = (PFN_SERIALIZE_VERSIONED_VGPU)(void *)GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature");
   }
   if (!pfn) {
      TR_LOG("vgpu: D3D12SerializeVersionedRootSignature unavailable");
      return E_NOTIMPL;
   }
   return pfn(pRootSignature, ppBlob, ppErrorBlob);
}

struct vgpu_blt_frame {
   struct vgpu_blt_frame *next;
   struct vgpu_blt_frame *failedNext;
   LONG heldAfterFailure;
   LONG refs;
   D3DKMT_HANDLE allocation;
   D3DKMT_HANDLE shadowFor;
   ID3D12Resource *readback;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2];
   UINT64 capacity;
   SIZE_T readSize;
   UINT rowBytes;
   BOOL nv12;
   BOOL published;
};

static ID3D12Resource *
vgpu_take_readback(PTRITON12_DEVICE dev, UINT64 size, UINT64 *capacity)
{
   ID3D12Resource *buffer = NULL;
   UINT best = ARRAYSIZE(dev->idleReadbacks);
   EnterCriticalSection(&dev->QueueLock);
   for (UINT i = 0; i < ARRAYSIZE(dev->idleReadbacks); ++i) {
      if (dev->idleReadbacks[i].buffer && dev->idleReadbacks[i].capacity >= size &&
          (best == ARRAYSIZE(dev->idleReadbacks) ||
           dev->idleReadbacks[i].capacity < dev->idleReadbacks[best].capacity))
         best = i;
   }
   if (best < ARRAYSIZE(dev->idleReadbacks)) {
      buffer = dev->idleReadbacks[best].buffer;
      *capacity = dev->idleReadbacks[best].capacity;
      dev->idleReadbacks[best].buffer = NULL;
   }
   LeaveCriticalSection(&dev->QueueLock);
   return buffer;
}

static void
vgpu_retire_readback(PTRITON12_DEVICE dev, struct vgpu_blt_frame *frame)
{
   ID3D12Resource *release = frame->readback;
   if (release && frame->published && !frame->heldAfterFailure && frame->capacity <= 32ull * 1024 * 1024) {
      UINT i;
      EnterCriticalSection(&dev->QueueLock);
      for (i = 0; i < ARRAYSIZE(dev->idleReadbacks); ++i)
         if (!dev->idleReadbacks[i].buffer)
            break;
      if (i == ARRAYSIZE(dev->idleReadbacks))
         i = dev->nextReadbackEviction++ % ARRAYSIZE(dev->idleReadbacks);
      release = dev->idleReadbacks[i].buffer;
      dev->idleReadbacks[i].buffer = frame->readback;
      dev->idleReadbacks[i].capacity = frame->capacity;
      LeaveCriticalSection(&dev->QueueLock);
   }
   if (release)
      ID3D12Resource_Release(release);
}

void
vgpuDestroyReadbacks(PTRITON12_DEVICE dev)
{
   for (UINT i = 0; i < ARRAYSIZE(dev->idleReadbacks); ++i)
      if (dev->idleReadbacks[i].buffer)
         ID3D12Resource_Release(dev->idleReadbacks[i].buffer);
}

/* The list owns the head and each frame owns its immutable successor. A
 * submitted batch retains its chain across list reset until the queue drain
 * and CPU copy finish. */
void
vgpuReleaseBlt(PTRITON12_DEVICE dev, struct vgpu_blt_frame *frame)
{
   while (frame && !InterlockedDecrement(&frame->refs)) {
      struct vgpu_blt_frame *next = frame->next;
      vgpu_retire_readback(dev, frame);
      triton12DeallocateKM(dev, &frame->allocation);
      HeapFree(GetProcessHeap(), 0, frame);
      frame = next;
   }
}

struct vgpu_blt_frame *
vgpuAcquireBlts(PTRITON12_LIST list)
{
   EnterCriticalSection(&list->pDev->QueueLock);
   struct vgpu_blt_frame *frames = list->blts;
   if (frames)
      InterlockedIncrement(&frames->refs);
   LeaveCriticalSection(&list->pDev->QueueLock);
   return frames;
}

void
vgpuDiscardBlts(PTRITON12_LIST list)
{
   EnterCriticalSection(&list->pDev->QueueLock);
   struct vgpu_blt_frame *frames = list->blts;
   list->blts = NULL;
   LeaveCriticalSection(&list->pDev->QueueLock);
   vgpuReleaseBlt(list->pDev, frames);
}

/* A failed drain can leave the host reading command-list resources after a
 * runtime reset. Retain the frame through native queue teardown in that case. */
void
vgpuHoldFailedBlts(PTRITON12_QUEUE queue, struct vgpu_blt_frame *frames)
{
   AcquireSRWLockExclusive(&queue->DrainLock);
   for (struct vgpu_blt_frame *f = frames; f; f = f->next) {
      if (InterlockedExchange(&f->heldAfterFailure, 1))
         continue;
      InterlockedIncrement(&f->refs);
      f->failedNext = queue->failedBlts;
      queue->failedBlts = f;
   }
   ReleaseSRWLockExclusive(&queue->DrainLock);
}

void
vgpuReleaseFailedBlts(PTRITON12_QUEUE queue)
{
   while (queue->failedBlts) {
      struct vgpu_blt_frame *f = queue->failedBlts;
      queue->failedBlts = f->failedNext;
      vgpuReleaseBlt(queue->pDev, f);
   }
}

static HRESULT
vgpu_allocate_blt_source(PTRITON12_DEVICE dev, UINT width, UINT height,
                         ULONGLONG cookie, D3DKMT_HANDLE *handle)
{
   VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX exchange = {0};
   vgpuInitBltAllocation(&exchange.Base, width, height);
   exchange.LookupCookie = cookie;
   D3D12DDI_ALLOCATION_INFO_0022 info = {0};
   info.pPrivateDriverData = &exchange;
   info.PrivateDriverDataSize = sizeof(exchange);
   D3D12DDICB_ALLOCATE_0022 alloc = {0};
   alloc.NumAllocations = 1;
   alloc.pAllocationInfo = &info;
   HRESULT hr = dev->pUMCallbacks->pfnAllocateCb(dev->hRTDevice, &alloc);
   if (FAILED(hr) || !info.hAllocation)
      return FAILED(hr) ? hr : E_FAIL;
   *handle = info.hAllocation;
   hr = tritonKmRequestResidency(&dev->Km, *handle);
   if (FAILED(hr))
      return hr;

   D3DDDI_MAPGPUVIRTUALADDRESS map = {0};
   map.hPagingQueue = dev->Km.hPagingQueue;
   map.hAllocation = *handle;
   map.SizeInPages = (exchange.Base.Size + 4095) / 4096;
   map.Protection.Write = 1;
   hr = dev->KTCallbacks.pfnMapGpuVirtualAddressCb(dev->Km.hRTDevice, &map);
   hr = tritonKmWaitPaging(&dev->Km, hr, map.PagingFenceValue);
   return SUCCEEDED(hr) && !map.VirtualAddress ? E_FAIL : hr;
}

BOOL
vgpuNeedsBltShadow(PTRITON12_DEVICE dev, D3DKMT_HANDLE allocation)
{
   VIOGPU_ESCAPE esc = { .Type = VIOGPU_BLT_SHADOW, .DataLength = sizeof(esc.BltShadow) };
   esc.BltShadow.Allocation = allocation;
   return SUCCEEDED(tritonKmEscape(&dev->Km, &esc)) && esc.BltShadow.Needed;
}

HRESULT
vgpuRecordBlt(PTRITON12_LIST list, PTRITON12_RESOURCE src, ULONGLONG cookie, D3DKMT_HANDLE *handle)
{
   PTRITON12_DEVICE dev = list->pDev;
   if (handle && (!dev->pUMCallbacks->pfnAllocateCb || !dev->pUMCallbacks->pfnDeallocateCb ||
       !dev->KTCallbacks.pfnMapGpuVirtualAddressCb || !dev->KTCallbacks.pfnLock2Cb ||
       !dev->KTCallbacks.pfnUnlock2Cb))
      return E_NOTIMPL;

   D3D12_RESOURCE_DESC tex;
   src->pResource->lpVtbl->GetDesc(src->pResource, &tex);
   const BOOL nv12 = tex.Format == DXGI_FORMAT_NV12;
   if (!tex.Width || tex.Width > UINT_MAX / 4 || !tex.Height ||
       (nv12 && ((tex.Width | tex.Height) & 1)))
      return E_INVALIDARG;

   struct vgpu_blt_frame *frame = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*frame));
   if (!frame)
      return E_OUTOFMEMORY;
   frame->refs = 1;
   frame->nv12 = nv12;
   frame->shadowFor = handle ? 0 : src->hKMAllocation;
   frame->rowBytes = (UINT)tex.Width * 4;
   const UINT planes = nv12 ? 2 : 1;
   UINT rows[2];
   UINT64 rowSizes[2], size;
   ID3D12Device_GetCopyableFootprints(dev->pDev, &tex, 0, planes, 0,
                                     frame->footprints, rows, rowSizes, &size);
   HRESULT hr = E_INVALIDARG;
   if (size == UINT64_MAX || size > SIZE_MAX || (UINT64)frame->rowBytes * tex.Height > SIZE_MAX)
      goto fail;
   for (UINT plane = 0; plane < planes; ++plane) {
      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp = &frame->footprints[plane];
      const UINT height = tex.Height >> plane;
      const UINT64 rowSize = nv12 ? tex.Width : frame->rowBytes;
      if (rows[plane] != height || fp->Footprint.Height != height || rowSizes[plane] != rowSize ||
          fp->Footprint.RowPitch < rowSize || fp->Offset > size ||
          (UINT64)(height - 1) * fp->Footprint.RowPitch + rowSize > size - fp->Offset)
         goto fail;
   }
   frame->readSize = (SIZE_T)size;

   D3D12_HEAP_PROPERTIES heap = {0};
   heap.Type = D3D12_HEAP_TYPE_READBACK;
   heap.CreationNodeMask = heap.VisibleNodeMask = 1;
   D3D12_RESOURCE_DESC buf = {0};
   buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   buf.Width = size;
   buf.Height = buf.DepthOrArraySize = buf.MipLevels = buf.SampleDesc.Count = 1;
   buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   frame->readback = vgpu_take_readback(dev, size, &frame->capacity);
   if (!frame->readback) {
      hr = ID3D12Device_CreateCommittedResource(dev->pDev, &heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                (void **)&frame->readback);
      if (FAILED(hr))
         goto fail;
      frame->capacity = size;
   }
   if (handle) {
      hr = vgpu_allocate_blt_source(dev, (UINT)tex.Width, tex.Height, cookie, &frame->allocation);
      if (FAILED(hr))
         goto fail;
   }

   D3D12_TEXTURE_COPY_LOCATION from = {0}, to = {0};
   from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   from.pResource = src->pResource;
   to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   to.pResource = frame->readback;
   for (UINT plane = 0; plane < planes; ++plane) {
      from.SubresourceIndex = plane;
      to.PlacedFootprint = frame->footprints[plane];
      ID3D12GraphicsCommandList_CopyTextureRegion(list->pList, &to, 0, 0, 0, &from, NULL);
   }
   if (handle)
      InterlockedIncrement(&frame->refs);
   EnterCriticalSection(&dev->QueueLock);
   frame->next = list->blts;
   list->blts = frame;
   LeaveCriticalSection(&dev->QueueLock);

   /* The runtime submits the kernel present after the DDI returns. Keep its
    * handle alive across list reset. Each present gets immutable storage;
    * VidMm retires prior allocations behind outstanding kernel packets. */
   if (handle) {
      struct vgpu_blt_frame *previous = InterlockedExchangePointer((void *volatile *)&src->lastBlt, frame);
      *handle = frame->allocation;
      vgpuReleaseBlt(dev, previous);
   }
   return S_OK;
fail:
   vgpuReleaseBlt(dev, frame);
   return hr;
}

static BYTE
vgpu_yuv_to_byte(int value)
{
   value += 128;
   if (value <= 0)
      return 0;
   return value >= 255 * 256 ? 255 : (BYTE)(value >> 8);
}

static void
vgpu_convert_nv12(BYTE *dst, UINT rowBytes, UINT height,
                  const BYTE *luma, UINT lumaPitch, const BYTE *chroma, UINT chromaPitch)
{
   // The legacy present DDI supplies no color space. Use studio-range BT.601.
   const UINT width = rowBytes / 4;
   for (UINT y = 0; y < height; ++y) {
      const BYTE *ys = luma + (SIZE_T)y * lumaPitch;
      const BYTE *uv = chroma + (SIZE_T)(y / 2) * chromaPitch;
      BYTE *rgb = dst + (SIZE_T)y * rowBytes;
      for (UINT x = 0; x < width; x += 2) {
         const int u = (int)uv[x] - 128;
         const int v = (int)uv[x + 1] - 128;
         const int blue = 516 * u;
         const int green = -100 * u - 208 * v;
         const int red = 409 * v;
         for (UINT i = 0; i < 2; ++i) {
            const int l = 298 * ((int)ys[x + i] - 16);
            rgb[0] = vgpu_yuv_to_byte(l + blue);
            rgb[1] = vgpu_yuv_to_byte(l + green);
            rgb[2] = vgpu_yuv_to_byte(l + red);
            rgb[3] = 255;
            rgb += 4;
         }
      }
   }
}

HRESULT
vgpuFinishBlts(PTRITON12_DEVICE dev, struct vgpu_blt_frame *frames)
{
   for (struct vgpu_blt_frame *f = frames; f; f = f->next) {
      if (f->published)
         continue;
      BYTE *mapped = NULL;
      D3D12_RANGE read = {0, f->readSize};
      HRESULT hr = ID3D12Resource_Map(f->readback, 0, &read, (void **)&mapped);
      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp = &f->footprints[0];
      if (f->shadowFor) {
         if (SUCCEEDED(hr)) {
            if (mapped) {
               VIOGPU_ESCAPE esc = { .Type = VIOGPU_BLT_SHADOW, .DataLength = sizeof(esc.BltShadow) };
               esc.BltShadow.Pixels = VioGpuUmPtr(mapped + fp->Offset);
               esc.BltShadow.Allocation = f->shadowFor;
               esc.BltShadow.Pitch = fp->Footprint.RowPitch;
               esc.BltShadow.Width = f->rowBytes / 4;
               esc.BltShadow.Height = fp->Footprint.Height;
               hr = tritonKmEscape(&dev->Km, &esc);
            } else {
               hr = E_FAIL;
            }
            const D3D12_RANGE written = {0};
            ID3D12Resource_Unmap(f->readback, 0, &written);
         }
         if (vgpuPresentTraceEnabled())
            vgpuPresentTrace(L"BGRA blt shadow alloc=0x%x %ux%u hr=0x%08lx", f->shadowFor,
                             f->rowBytes / 4, fp->Footprint.Height, (unsigned long)hr);
         f->published = TRUE;
         continue;
      }
      if (FAILED(hr))
         return hr;
      D3DDDICB_LOCK2 lock = {0};
      lock.hAllocation = f->allocation;
      hr = dev->KTCallbacks.pfnLock2Cb(dev->Km.hRTDevice, &lock);
      if (SUCCEEDED(hr)) {
         if (lock.pData && mapped) {
            BYTE *dst = lock.pData;
            const BYTE *src = mapped + fp->Offset;
            if (f->nv12)
               vgpu_convert_nv12(dst, f->rowBytes, fp->Footprint.Height,
                                 src, fp->Footprint.RowPitch, mapped + f->footprints[1].Offset,
                                 f->footprints[1].Footprint.RowPitch);
            else
               for (UINT y = 0; y < fp->Footprint.Height; y++)
                  memcpy(dst + (SIZE_T)y * f->rowBytes, src + (SIZE_T)y * fp->Footprint.RowPitch,
                         f->rowBytes);
            if (vgpuPresentTraceEnabled()) {
               UINT nonblack = 0, alpha = 0;
               const UINT width = f->rowBytes / 4;
               const UINT height = fp->Footprint.Height;
               for (UINT y = 1; y <= 5; ++y)
                  for (UINT x = 1; x <= 5; ++x) {
                     const BYTE *pixel = dst + (SIZE_T)((UINT64)height * y / 6) * f->rowBytes +
                                         (SIZE_T)((UINT64)width * x / 6) * 4;
                     nonblack += (pixel[0] | pixel[1] | pixel[2]) != 0;
                     alpha += pixel[3] != 0;
                  }
               vgpuPresentTrace(L"coherent ready alloc=0x%x %ux%u nv12=%u rgb=%u/25 alpha=%u/25",
                                f->allocation, width, height, (unsigned)f->nv12, nonblack, alpha);
            }
         } else {
            hr = E_FAIL;
         }
         D3DDDICB_UNLOCK2 unlock = {0};
         unlock.hAllocation = f->allocation;
         HRESULT unlockHr = dev->KTCallbacks.pfnUnlock2Cb(dev->Km.hRTDevice, &unlock);
         if (FAILED(unlockHr))
            hr = unlockHr;
      }
      D3D12_RANGE written = {0};
      ID3D12Resource_Unmap(f->readback, 0, &written);
      if (FAILED(hr))
         return hr;
      f->published = TRUE;
      static LONG count;
      static LONG nv12Count;
      LONG n = InterlockedIncrement(f->nv12 ? &nv12Count : &count);
      if (n <= 4 || !(n & 255))
         TR_LOG("12.Blt: %sreadback #%ld %ux%u alloc=0x%x", f->nv12 ? "NV12 " : "", n,
                f->rowBytes / 4, fp->Footprint.Height, f->allocation);
   }
   return S_OK;
}
