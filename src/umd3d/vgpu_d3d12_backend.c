/*
 * vgpu D3D12 backend glue: the pieces of Triton's D3D12 DDI layer that the
 * upstream Neptune build gets from its wire protocol (host rings, the host's
 * root-signature serializer), answered in-process for the vkd3d-proton device
 * (see npt_d3d12_create_device_internal in vgpu_triton_backend.c).
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#include "triton12.h"
#include "triton_log.h"
#include "vgpu_blt.h"
#include "vgpu_blt_pixels.h"
#include "vgpu_blt_convert.h"
#include "vgpu_fence_relay.h"
#include "vgpu_modules.h"

#include "vgpu_blt_convert_d3d12.h"

static const GUID vgpu_IID_ID3D12DXVKInteropDevice = {
   0x39da4e09, 0xbd1c, 0x4198, {0x9f, 0xae, 0x86, 0xbb, 0xe3, 0xbe, 0x41, 0xfd},
};

HMODULE
vgpuDeviceModule12(ID3D12Device *device)
{
   vgpu_vk_interop *interop;
   if (FAILED(ID3D12Device_QueryInterface(device, &vgpu_IID_ID3D12DXVKInteropDevice, (void **)&interop)))
      return NULL;
   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice vk_device;
   HRESULT hr = interop->lpVtbl->GetVulkanHandles(interop, &instance, &physical, &vk_device);
   interop->lpVtbl->Release(interop);
   return SUCCEEDED(hr) ? vgpuDeviceModule(instance, vk_device) : NULL;
}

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
   struct vgpu_fence_signaler signaler;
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
   if (relay->signaler.fence) {
      hr = vgpuFenceSignalerPublish(&relay->signaler, value);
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
         fputs(relay->signaler.fence ?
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
   vgpuFenceSignalerDestroy(&relay->signaler);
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
   HMODULE core = vgpuVkd3dModule();
   return core ? (void *)GetProcAddress(core, "vkd3d_vgpu_cancel_fence_event") : NULL;
}

BOOL
vgpuCancelDrainEvent(PTRITON12_QUEUE q, HANDLE event)
{
   vgpu_cancel_fence_event cancel = vgpuDrainFenceCancelExport();
   return cancel && SUCCEEDED(cancel(q->pDrainFence, event));
}

HRESULT
vgpuWaitCompanionFence(ID3D12Device *device, ID3D12Fence *fence)
{
   vgpu_cancel_fence_event cancel = vgpuDrainFenceCancelExport();
   if (!cancel)
      return E_NOINTERFACE;

   HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
   if (!event)
      return HRESULT_FROM_WIN32(GetLastError());

   HRESULT hr = ID3D12Fence_SetEventOnCompletion(fence, 1, event);
   if (FAILED(hr)) {
      CloseHandle(event);
      return hr;
   }

   const DWORD wait = WaitForSingleObject(event, 2000);
   const DWORD error = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
   // The event is a borrowed handle in vkd3d until notification or cancellation.
   if (wait == WAIT_OBJECT_0 || SUCCEEDED(cancel(fence, event)))
      CloseHandle(event);

   hr = ID3D12Device_GetDeviceRemovedReason(device);
   if (FAILED(hr))
      return hr;
   return ID3D12Fence_GetCompletedValue(fence) == 1 ? S_OK : HRESULT_FROM_WIN32(error);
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
      LUID luid = device->pAdapter->AdapterLuid;
      if (!luid.HighPart && !luid.LowPart)
         device->pDev->lpVtbl->GetAdapterLuid(device->pDev, &luid);
      const HRESULT hr = vgpuFenceSignalerInit(&relay->signaler, luid, wait->consumer_fence, wait->log);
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
   const BOOL private_device = mode != L'1';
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

struct vgpu_bar_readback {
   struct vgpu_blt_convert conversion;
   ID3D12Resource *buffer;
   D3DKMT_HANDLE allocation;
   HANDLE retired;
   ULONGLONG serial;
   VIOGPU_CREATE_ALLOCATION_ALIAS alias;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
   UINT activeWidth, activeHeight;
   BOOL inUse;
};

struct vgpu_blt_frame {
   struct vgpu_blt_frame *next;
   struct vgpu_blt_frame *failedNext;
   LONG heldAfterFailure;
   LONG refs;
   D3DKMT_HANDLE allocation;
   D3DKMT_HANDLE shadowFor;
   ID3D12Resource *readback;
   struct vgpu_bar_readback *pooled;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2];
   UINT64 capacity;
   SIZE_T readSize;
   UINT rowBytes;
   DXGI_FORMAT srcFormat;
   BOOL published;
   BOOL bar;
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
   if (release && !frame->bar && frame->published && !frame->heldAfterFailure && frame->capacity <= 32ull * 1024 * 1024) {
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

static void
vgpu_destroy_bar_readback(PTRITON12_DEVICE dev, struct vgpu_bar_readback *slot)
{
   if (!slot)
      return;
   if (slot->allocation && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Blt12 pool destroy allocation=0x%x serial=%llu", slot->allocation, slot->serial);
   triton12DeallocateKM(dev, &slot->allocation);
   vgpu_blt_convert_destroy(&slot->conversion);
   if (slot->buffer)
      ID3D12Resource_Release(slot->buffer);
   if (slot->retired)
      CloseHandle(slot->retired);
   HeapFree(GetProcessHeap(), 0, slot);
}

void
vgpuDestroyReadbacks(PTRITON12_DEVICE dev)
{
   for (UINT i = 0; i < ARRAYSIZE(dev->barReadbacks); ++i)
      vgpu_destroy_bar_readback(dev, dev->barReadbacks[i]);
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
      if (frame->pooled) {
         // A failed or unsubmitted frame may still have GPU references or an armed lease.
         if (frame->published && !frame->heldAfterFailure) {
            EnterCriticalSection(&dev->QueueLock);
            frame->pooled->inUse = FALSE;
            LeaveCriticalSection(&dev->QueueLock);
         }
         HeapFree(GetProcessHeap(), 0, frame);
         frame = next;
         continue;
      }
      const BOOL trace = frame->allocation && vgpuPresentTraceEnabled();
      const D3DKMT_HANDLE allocation = frame->allocation;
      LARGE_INTEGER start, released, end;
      if (trace)
         QueryPerformanceCounter(&start);
      vgpu_retire_readback(dev, frame);
      if (trace)
         QueryPerformanceCounter(&released);
      triton12DeallocateKM(dev, &frame->allocation);
      if (trace) {
         QueryPerformanceCounter(&end);
         vgpuPresentTrace(L"Blt12 retire bar=%u allocation=0x%x bytes=%llu release=%lld deallocate=%lld",
                          frame->bar, allocation, (unsigned long long)frame->readSize,
                          released.QuadPart - start.QuadPart, end.QuadPart - released.QuadPart);
      }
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

static D3DKMT_HANDLE
vgpu_allocate_d3d12_bar_alias(PTRITON12_DEVICE dev, const VIOGPU_CREATE_ALLOCATION_ALIAS *alias)
{
   D3D12DDI_ALLOCATION_INFO_0022 info = {
      .pPrivateDriverData = alias, .PrivateDriverDataSize = sizeof(*alias),
   };
   D3D12DDICB_ALLOCATE_0022 alloc = {.NumAllocations = 1, .pAllocationInfo = &info};
   const HRESULT hr = dev->pUMCallbacks->pfnAllocateCb(dev->hRTDevice, &alloc);
   if (SUCCEEDED(hr) && info.hAllocation && SUCCEEDED(tritonKmRequestResidency(&dev->Km, info.hAllocation)))
      return info.hAllocation;
   triton12DeallocateKM(dev, &info.hAllocation);
   return 0;
}

static BOOL
vgpu_allocate_bar_blt(PTRITON12_DEVICE dev, struct vgpu_blt_frame *frame, UINT width, UINT height,
                      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp, VIOGPU_CREATE_ALLOCATION_ALIAS *createdAlias)
{
   HMODULE core = vgpuVkd3dModule();
   HRESULT (WINAPI *create)(ID3D12Device *, UINT64, ID3D12Resource **) =
      core ? (void *)GetProcAddress(core, "vkd3d_vgpu_create_blt_readback") : NULL;
   HANDLE (WINAPI *get_share)(ID3D12Resource *) =
      core ? (void *)GetProcAddress(core, "vkd3d_vgpu_resource_kmt") : NULL;
   if (!create || !get_share)
      return FALSE;

   const BOOL trace = vgpuPresentTraceEnabled();
   LARGE_INTEGER start, created, exported, registered, end;
   if (trace)
      QueryPerformanceCounter(&start);
   const UINT64 bytes = fp->Offset + (UINT64)fp->Footprint.Height * fp->Footprint.RowPitch;
   HRESULT hr = create(dev->pDev, bytes, &frame->readback);
   if (FAILED(hr))
      return FALSE;

   VIOGPU_CREATE_ALLOCATION_ALIAS alias;
   if (trace)
      QueryPerformanceCounter(&created);
   HANDLE share = get_share(frame->readback);
   if (trace)
      QueryPerformanceCounter(&exported);
   if (fp->Offset <= UINT_MAX &&
       vgpuPrepareBarBltAlias(&dev->Km, share, fp->Footprint.Width, fp->Footprint.Height,
                              fp->Footprint.RowPitch, (UINT)fp->Offset, &alias)) {
      if (width != fp->Footprint.Width || height != fp->Footprint.Height)
         vgpuResizeBarBltAlias(&alias, width, height);
      if (trace)
         QueryPerformanceCounter(&registered);
      frame->allocation = vgpu_allocate_d3d12_bar_alias(dev, &alias);
      if (frame->allocation) {
         frame->bar = TRUE;
         *createdAlias = alias;
         if (trace) {
            QueryPerformanceCounter(&end);
            vgpuPresentTrace(L"Blt12 setup allocation=0x%x size=%ux%u create_export=%lld handle=%lld register=%lld alias=%lld",
                             frame->allocation, width, height, created.QuadPart - start.QuadPart,
                             exported.QuadPart - created.QuadPart, registered.QuadPart - exported.QuadPart,
                             end.QuadPart - registered.QuadPart);
         }
         return TRUE;
      }
   }

   ID3D12Resource_Release(frame->readback);
   frame->readback = NULL;
   return FALSE;
}

static BOOL
vgpu_bar_readback_matches(const struct vgpu_bar_readback *slot, const struct vgpu_blt_frame *frame)
{
   const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *a = &slot->layout, *b = &frame->footprints[0];
   return a->Offset == b->Offset && a->Footprint.Width >= b->Footprint.Width &&
          a->Footprint.Height >= b->Footprint.Height && a->Footprint.Depth == b->Footprint.Depth &&
          a->Footprint.RowPitch >= b->Footprint.RowPitch && a->Footprint.Format == b->Footprint.Format;
}

static BOOL
vgpu_acquire_bar_readback(PTRITON12_LIST list, ID3D12Resource *source, struct vgpu_blt_frame *frame, UINT width, UINT height)
{
   PTRITON12_DEVICE dev = list->pDev;
   struct vgpu_bar_readback *slot = NULL, *evicted = NULL;
   UINT index = ARRAYSIZE(dev->barReadbacks);
   BOOL fresh = FALSE;
   BOOL largerBusy = FALSE;
   UINT capacityWidth = width, capacityHeight = height;

   EnterCriticalSection(&dev->QueueLock);
   for (UINT i = 0; i < ARRAYSIZE(dev->barReadbacks); ++i) {
      struct vgpu_bar_readback *candidate = dev->barReadbacks[i];
      if (!candidate) {
         index = i;
         continue;
      }
      if (candidate->layout.Footprint.Format == frame->footprints[0].Footprint.Format) {
         capacityWidth = vgpuBarExtent(capacityWidth, candidate->layout.Footprint.Width);
         capacityHeight = vgpuBarExtent(capacityHeight, candidate->layout.Footprint.Height);
      }
      const BOOL fits = vgpu_bar_readback_matches(candidate, frame);
      if (candidate->inUse || WaitForSingleObject(candidate->retired, 0) != WAIT_OBJECT_0) {
         if (fits && (candidate->activeWidth > width || candidate->activeHeight > height))
            largerBusy = TRUE;
         continue;
      }
      if (fits) {
         slot = candidate;
         index = i;
         break;
      }
      if (index == ARRAYSIZE(dev->barReadbacks))
         index = i;
   }
   if (!slot && !largerBusy && index < ARRAYSIZE(dev->barReadbacks)) {
      slot = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*slot));
      if (slot) {
         evicted = dev->barReadbacks[index];
         slot->layout = frame->footprints[0];
         slot->layout.Footprint.Width = capacityWidth;
         slot->layout.Footprint.Height = capacityHeight;
         if (slot->layout.Footprint.RowPitch < capacityWidth * 4)
            slot->layout.Footprint.RowPitch = capacityWidth * 4;
         dev->barReadbacks[index] = slot;
         fresh = TRUE;
      }
   }
   if (slot) {
      slot->activeWidth = width;
      slot->activeHeight = height;
      slot->inUse = TRUE;
   }
   LeaveCriticalSection(&dev->QueueLock);

   if (!slot) {
      if (vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"Blt12 pool fallback size=%ux%u reason=no-retired-slot", width, height);
      return FALSE;
   }

   vgpu_destroy_bar_readback(dev, evicted);
   if (fresh) {
      slot->retired = CreateEventW(NULL, TRUE, TRUE, NULL);
      if (!slot->retired || !vgpu_allocate_bar_blt(dev, frame, width, height, &slot->layout, &slot->alias)) {
         if (vgpuPresentTraceEnabled())
            vgpuPresentTrace(L"Blt12 pool fallback size=%ux%u reason=allocation", width, height);
         EnterCriticalSection(&dev->QueueLock);
         dev->barReadbacks[index] = NULL;
         LeaveCriticalSection(&dev->QueueLock);
         vgpu_destroy_bar_readback(dev, slot);
         return FALSE;
      }
      slot->buffer = frame->readback;
      slot->allocation = frame->allocation;
   } else if (slot->alias.Base.Base.OptionsShared.width != width ||
              slot->alias.Base.Base.OptionsShared.height != height) {
      VIOGPU_CREATE_ALLOCATION_ALIAS alias = slot->alias;
      vgpuResizeBarBltAlias(&alias, width, height);
      D3DKMT_HANDLE replacement = vgpu_allocate_d3d12_bar_alias(dev, &alias);
      if (!replacement) {
         EnterCriticalSection(&dev->QueueLock);
         slot->inUse = FALSE;
         LeaveCriticalSection(&dev->QueueLock);
         if (vgpuPresentTraceEnabled())
            vgpuPresentTrace(L"Blt12 pool fallback size=%ux%u reason=resize-alias", width, height);
         return FALSE;
      }
      triton12DeallocateKM(dev, &slot->allocation);
      slot->allocation = replacement;
      slot->alias = alias;
   }

   struct vgpu_blt_convert_batch batch = {0};
   if ((frame->srcFormat == DXGI_FORMAT_R10G10B10A2_UNORM || vgpuBltRgba(frame->srcFormat)) &&
       !vgpu_begin_blt_conversion(dev->pDev, (ID3D12GraphicsCommandList *)list->pList, source, slot->buffer,
                          &slot->conversion, &slot->layout, &batch)) {
      frame->bar = FALSE;
      frame->readback = NULL;
      frame->allocation = 0;
      EnterCriticalSection(&dev->QueueLock);
      slot->inUse = FALSE;
      LeaveCriticalSection(&dev->QueueLock);
      if (vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"Blt12 conversion fallback reason=interop fmt=%u", frame->srcFormat);
      return FALSE;
   }

   VIOGPU_ESCAPE lease = { .Type = VIOGPU_BLT_BAR_LEASE, .DataLength = sizeof(lease.BltBarLease) };
   lease.BltBarLease.Allocation = slot->allocation;
   lease.BltBarLease.LookupCookie = slot->alias.Base.LookupCookie;
   lease.BltBarLease.Serial = ++slot->serial;
   lease.BltBarLease.CompletionEvent = VioGpuUmHandle(slot->retired);
   lease.BltBarLease.Width = width;
   lease.BltBarLease.Height = height;
   const HRESULT hr = tritonKmEscape(&dev->Km, &lease);
   if (batch.interop) {
      if (SUCCEEDED(hr)) {
         vgpu_blt_convert_record(&slot->conversion, batch.cmd, batch.image, batch.layout, batch.buffer,
                           batch.offset, slot->layout.Footprint.RowPitch, width, height);
         if (vgpuPresentTraceEnabled())
            vgpuPresentTrace(L"Blt12 %ls GPU size=%ux%u", vgpuBltRgba(frame->srcFormat) ? L"RGBA8" : L"RGB10",
                             width, height);
      }
      batch.interop->lpVtbl->EndVkCommandBufferInterop(batch.interop, (ID3D12CommandList *)list->pList);
      batch.interop->lpVtbl->Release(batch.interop);
   }
   if (FAILED(hr)) {
      frame->bar = FALSE;
      frame->readback = NULL;
      frame->allocation = 0;
      if (vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"Blt12 pool fallback size=%ux%u reason=lease hr=0x%08lx", width, height, (unsigned long)hr);
      return FALSE;
   }

   frame->readback = slot->buffer;
   frame->allocation = slot->allocation;
   frame->bar = TRUE;
   frame->pooled = slot;
   frame->footprints[0].Footprint.RowPitch = slot->layout.Footprint.RowPitch;
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Blt12 pool frame allocation=0x%x size=%ux%u capacity=%ux%u serial=%llu reused=%u",
                       slot->allocation, width, height, slot->layout.Footprint.Width,
                       slot->layout.Footprint.Height, slot->serial, !fresh);
   return TRUE;
}

BOOL
vgpuNeedsBltShadow(PTRITON12_DEVICE dev, D3DKMT_HANDLE allocation)
{
   VIOGPU_ESCAPE esc = { .Type = VIOGPU_BLT_SHADOW, .DataLength = sizeof(esc.BltShadow) };
   esc.BltShadow.Allocation = allocation;
   return SUCCEEDED(tritonKmEscape(&dev->Km, &esc)) && esc.BltShadow.Needed;
}

static HRESULT
vgpu_record_blt(PTRITON12_LIST list, PTRITON12_RESOURCE src, ULONGLONG cookie, D3DKMT_HANDLE *handle, BOOL tryBar)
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
   frame->srcFormat = tex.Format;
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
   const BOOL rgb10 = tex.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
   const BOOL convert = vgpuBltRgba(tex.Format) || (rgb10 && vgpu_rgb10_enabled());
   if (tryBar && tex.Width <= 4096 && tex.Height <= 4096 &&
       (vgpuBltBgra(tex.Format) || (convert && tex.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN)))
      vgpu_acquire_bar_readback(list, src->pResource, frame, (UINT)tex.Width, tex.Height);
   if (!frame->bar)
      frame->readback = vgpu_take_readback(dev, size, &frame->capacity);
   if (!frame->readback) {
      hr = ID3D12Device_CreateCommittedResource(dev->pDev, &heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                (void **)&frame->readback);
      if (FAILED(hr))
         goto fail;
      frame->capacity = size;
   }
   if (handle && !frame->bar) {
      hr = vgpu_allocate_blt_source(dev, (UINT)tex.Width, tex.Height, cookie, &frame->allocation);
      if (FAILED(hr))
         goto fail;
   }

   D3D12_TEXTURE_COPY_LOCATION from = {0}, to = {0};
   from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
   from.pResource = src->pResource;
   to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
   to.pResource = frame->readback;
   const UINT copyPlanes = frame->bar && convert ? 0 : planes;
   for (UINT plane = 0; plane < copyPlanes; ++plane) {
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
    * handle alive across list reset. A pooled buffer also needs its kernel
    * lease to retire before a later present can write to it. */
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

HRESULT
vgpuRecordBlt(PTRITON12_LIST list, PTRITON12_RESOURCE src, ULONGLONG cookie, D3DKMT_HANDLE *handle)
{
   return vgpu_record_blt(list, src, cookie, handle, FALSE);
}

HRESULT
vgpuRecordLegacyBlt(PTRITON12_LIST list, PTRITON12_RESOURCE src, ULONGLONG cookie, D3DKMT_HANDLE *handle)
{
   return vgpu_record_blt(list, src, cookie, handle, TRUE);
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
      if (f->bar) {
         if (vgpuPresentTraceEnabled())
            vgpuPresentTrace(L"BAR readback ready alloc=0x%x bytes=%llu fmt=%u",
                             f->allocation, (unsigned long long)f->readSize, f->srcFormat);
         f->published = TRUE;
         continue;
      }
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
            if (f->srcFormat == DXGI_FORMAT_NV12) {
               vgpu_convert_nv12(dst, f->rowBytes, fp->Footprint.Height,
                                 src, fp->Footprint.RowPitch, mapped + f->footprints[1].Offset,
                                 f->footprints[1].Footprint.RowPitch);
            } else {
               for (UINT y = 0; y < fp->Footprint.Height; y++) {
                  BYTE *dstRow = dst + (SIZE_T)y * f->rowBytes;
                  const BYTE *srcRow = src + (SIZE_T)y * fp->Footprint.RowPitch;
                  if (f->srcFormat == DXGI_FORMAT_R10G10B10A2_UNORM)
                     vgpu_r10g10b10a2_to_bgra8(dstRow, srcRow, f->rowBytes / 4);
                  else if (vgpuBltRgba(f->srcFormat))
                     vgpu_rgba_to_bgra(dstRow, srcRow, f->rowBytes / 4);
                  else
                     memcpy(dstRow, srcRow, f->rowBytes);
               }
            }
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
               vgpuPresentTrace(L"coherent ready alloc=0x%x %ux%u nv12=%u rgb=%u/25 alpha=%u/25 fmt=%u",
                                f->allocation, width, height, f->srcFormat == DXGI_FORMAT_NV12,
                                nonblack, alpha, (unsigned)f->srcFormat);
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
      const BOOL nv12 = f->srcFormat == DXGI_FORMAT_NV12;
      LONG n = InterlockedIncrement(nv12 ? &nv12Count : &count);
      if (n <= 4 || !(n & 255))
         TR_LOG("12.Blt: %sreadback #%ld %ux%u alloc=0x%x", nv12 ? "NV12 " : "", n,
                f->rowBytes / 4, fp->Footprint.Height, f->allocation);
   }
   return S_OK;
}
