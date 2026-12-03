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

typedef LONG (WINAPI *vgpu_arm_queue_fence)(VkQueue, HANDLE, uint32_t *, uint32_t *, uint32_t *);

struct vgpu_scheduler_timing {
   UINT count;
   LONGLONG total;
   LONGLONG max;
};

static LONGLONG
vgpuSchedulerWaitTicks(void)
{
   LARGE_INTEGER ticks;
   QueryPerformanceCounter(&ticks);
   return ticks.QuadPart;
}

static void
vgpuSchedulerTimingAdd(struct vgpu_scheduler_timing *timing, LONGLONG elapsed)
{
   timing->count++;
   timing->total += elapsed;
   if (elapsed > timing->max)
      timing->max = elapsed;
}

static void
vgpuSchedulerTimingPrint(const char *name, const struct vgpu_scheduler_timing *timing, double us)
{
   const double mean = timing->count ? timing->total * us / timing->count : 0.0;
   fprintf(stderr, "Triton scheduler timing: %s count=%u mean_us=%.1f max_us=%.1f\n",
           name, timing->count, mean, timing->max * us);
}

#define VGPU_SCHEDULER_MARKERS 8

struct vgpu_scheduler_wait;

struct vgpu_scheduler_marker {
   struct vgpu_scheduler_wait *relay;
   HANDLE event;
   PTP_WAIT wait;
   UINT64 value;
   LONGLONG start;
   LONGLONG registered;
   BOOL busy;
};

struct vgpu_scheduler_wait {
   PTRITON12_QUEUE queue;
   vgpu_vk_interop *interop;
   VkQueue vk_queue;
   vgpu_arm_queue_fence arm;
   D3DKMT_HANDLE fence;
   SRWLOCK lock;
   UINT64 published;
   UINT64 last_wait;
   UINT marker_count;
   struct vgpu_scheduler_marker markers[VGPU_SCHEDULER_MARKERS];
   BOOL disabled;
   BOOL timing_enabled;
   BOOL async_present;
   UINT present_batches;
   UINT pending;
   UINT peak_pending;
   UINT queued;
   UINT completed;
   UINT fallback_busy;
   UINT fallback_disabled;
   UINT fallback_failed;
   UINT timeout_count;
   struct vgpu_scheduler_timing queue_lock;
   struct vgpu_scheduler_timing marker_submit;
   struct vgpu_scheduler_timing queue_unlock;
   struct vgpu_scheduler_timing scheduler_wait;
   struct vgpu_scheduler_timing marker_to_callback;
   struct vgpu_scheduler_timing registration_to_callback;
   struct vgpu_scheduler_timing signal;
};

/* The host retires markers in order on this queue. Their Windows callbacks
 * can run out of order, so serialize publication and skip older values. */
static HRESULT
vgpuSchedulerWaitSignal(struct vgpu_scheduler_wait *relay, UINT64 value)
{
   if (value <= relay->published)
      return S_OK;

   PTRITON12_DEVICE device = relay->queue->pDev;
   const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
      .ObjectCount = 1,
      .ObjectHandleArray = &relay->fence,
      .FenceValueArray = &value,
   };
   const LONGLONG start = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   const HRESULT hr = device->KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb(device->hRTDevice.handle,
                                                                                 &signal);
   if (relay->timing_enabled)
      vgpuSchedulerTimingAdd(&relay->signal, vgpuSchedulerWaitTicks() - start);
   if (SUCCEEDED(hr))
      relay->published = value;
   return hr;
}

void
vgpuSchedulerWaitNativeComplete(PTRITON12_QUEUE q, UINT64 completed)
{
   struct vgpu_scheduler_wait *relay = q->SchedulerWait;
   if (!relay)
      return;

   AcquireSRWLockExclusive(&relay->lock);
   /* The synchronous path can also satisfy already queued WDDM waits if
    * their callbacks have been delayed or their marker was lost. */
   if (relay->disabled && completed != UINT64_MAX)
      vgpuSchedulerWaitSignal(relay, completed < relay->last_wait ? completed : relay->last_wait);
   ReleaseSRWLockExclusive(&relay->lock);
}

BOOL
vgpuSchedulerWaitPresentBoundary(PTRITON12_QUEUE q)
{
   struct vgpu_scheduler_wait *relay = q->SchedulerWait;
   if (!relay)
      return TRUE;

   if (relay->timing_enabled) {
      AcquireSRWLockExclusive(&relay->lock);
      relay->present_batches++;
      ReleaseSRWLockExclusive(&relay->lock);
   }
   return !relay->async_present;
}

static VOID CALLBACK
vgpuSchedulerWaitComplete(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WAIT wait, TP_WAIT_RESULT result)
{
   (void)instance;
   (void)wait;
   struct vgpu_scheduler_marker *marker = context;
   struct vgpu_scheduler_wait *relay = marker->relay;
   const LONGLONG entry = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   const UINT64 reached = result != WAIT_OBJECT_0 ?
      ID3D12Fence_GetCompletedValue(relay->queue->pDrainFence) : 0;
   AcquireSRWLockExclusive(&relay->lock);

   if (result == WAIT_OBJECT_0) {
      if (relay->timing_enabled) {
         vgpuSchedulerTimingAdd(&relay->marker_to_callback, entry - marker->start);
         vgpuSchedulerTimingAdd(&relay->registration_to_callback, entry - marker->registered);
      }
      const HRESULT hr = vgpuSchedulerWaitSignal(relay, marker->value);
      if (SUCCEEDED(hr)) {
         if (++relay->completed == 1 && relay->timing_enabled)
            fputs("Triton scheduler wait: first host marker relayed\n", stderr);
      } else {
         relay->disabled = TRUE;
         fprintf(stderr, "Triton scheduler wait: WDDM signal failed 0x%08lx\n", (unsigned long)hr);
      }
      marker->busy = FALSE;
      relay->pending--;
   } else {
      relay->timeout_count++;
      relay->disabled = TRUE;
      if (reached != UINT64_MAX && reached >= marker->value)
         vgpuSchedulerWaitSignal(relay, marker->value);
      else if (marker->value > relay->published)
         fputs("Triton scheduler wait: host marker and native fence did not complete\n", stderr);
      /* A late host response may still set this event. */
   }

   ReleaseSRWLockExclusive(&relay->lock);
}

void
vgpuSchedulerWaitDestroy(PTRITON12_QUEUE q)
{
   struct vgpu_scheduler_wait *relay = q->SchedulerWait;
   if (!relay)
      return;

   for (UINT i = 0; i < ARRAYSIZE(relay->markers); i++) {
      if (relay->markers[i].wait)
         SetThreadpoolWait(relay->markers[i].wait, NULL, NULL);
   }
   for (UINT i = 0; i < ARRAYSIZE(relay->markers); i++) {
      struct vgpu_scheduler_marker *marker = &relay->markers[i];
      if (marker->wait) {
         WaitForThreadpoolWaitCallbacks(marker->wait, TRUE);
         CloseThreadpoolWait(marker->wait);
      }
      if (marker->event)
         CloseHandle(marker->event);
   }

   if (relay->timing_enabled) {
      LARGE_INTEGER frequency;
      QueryPerformanceFrequency(&frequency);
      const double us = 1e6 / frequency.QuadPart;
      fprintf(stderr, "Triton scheduler timing: queued=%u relayed=%u fallback_busy=%u "
                      "fallback_disabled=%u fallback_failed=%u timeouts=%u native_signals=0 relay=threadpool\n",
              relay->queued, relay->completed, relay->fallback_busy, relay->fallback_disabled,
              relay->fallback_failed, relay->timeout_count);
      fprintf(stderr, "Triton scheduler timing: marker_slots=%u peak_pending=%u\n",
              relay->marker_count, relay->peak_pending);
      fprintf(stderr, "Triton scheduler timing: present_batches=%u present_copy=%s\n",
              relay->present_batches, relay->async_present ? "relay" : "drain");
      vgpuSchedulerTimingPrint("queue_lock", &relay->queue_lock, us);
      vgpuSchedulerTimingPrint("marker_submit", &relay->marker_submit, us);
      vgpuSchedulerTimingPrint("queue_unlock", &relay->queue_unlock, us);
      vgpuSchedulerTimingPrint("scheduler_wait", &relay->scheduler_wait, us);
      vgpuSchedulerTimingPrint("marker_to_callback", &relay->marker_to_callback, us);
      vgpuSchedulerTimingPrint("registration_to_callback", &relay->registration_to_callback, us);
      vgpuSchedulerTimingPrint("signal_wddm", &relay->signal, us);
   }
   if (relay->fence) {
      PTRITON12_DEVICE device = q->pDev;
      D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = relay->fence };
      const HRESULT hr = device->KTCallbacks.pfnDestroySynchronizationObjectCb(device->hRTDevice.handle, &destroy);
      if (FAILED(hr))
         TR_LOG("12.SchedulerWait: WDDM fence destroy failed 0x%08lx", (unsigned long)hr);
   }
   if (relay->interop)
      relay->interop->lpVtbl->Release(relay->interop);
   HeapFree(GetProcessHeap(), 0, relay);
   q->SchedulerWait = NULL;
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
       !device->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb ||
       !device->KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb)
      return;

   struct vgpu_scheduler_wait *relay = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*relay));
   if (!relay)
      return;
   q->SchedulerWait = relay;
   relay->queue = q;
   if (FAILED(ID3D12Device_QueryInterface(device->pDev, &vgpu_IID_ID3D12DXVKInteropDevice,
                                          (void **)&relay->interop)))
      goto unavailable;

   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice vk_device;
   UINT32 family;
   if (FAILED(relay->interop->lpVtbl->GetVulkanHandles(relay->interop, &instance, &physical, &vk_device)) ||
       FAILED(relay->interop->lpVtbl->GetVulkanQueueInfo(relay->interop, q->pQueue, &relay->vk_queue, &family)))
      goto unavailable;

   HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
   PFN_vkGetInstanceProcAddr gipa = loader ? (void *)GetProcAddress(loader, "vkGetInstanceProcAddr") : NULL;
   PFN_vkGetDeviceProcAddr gdpa = gipa ? (void *)gipa(instance, "vkGetDeviceProcAddr") : NULL;
   PFN_vkVoidFunction submit = gdpa ? gdpa(vk_device, "vkQueueSubmit") : NULL;
   HMODULE icd;
   /* Only pass the queue to the module that vkd3d actually dispatches to. */
   if (!submit || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     (LPCWSTR)submit, &icd))
      goto unavailable;
   relay->arm = (void *)GetProcAddress(icd, "vgpuVenusArmQueueFence");
#ifndef _WIN64
   if (!relay->arm)
      relay->arm = (void *)GetProcAddress(icd, "vgpuVenusArmQueueFence@20");
#endif
   if (!relay->arm)
      goto unavailable;

   InitializeSRWLock(&relay->lock);
   relay->marker_count =
      GetEnvironmentVariableW(L"VGPU_D3D12_SCHEDULER_SINGLE_MARKER", option, ARRAYSIZE(option)) == 1 &&
      option[0] == L'1' ? 1 : ARRAYSIZE(relay->markers);
   for (UINT i = 0; i < relay->marker_count; i++) {
      struct vgpu_scheduler_marker *marker = &relay->markers[i];
      marker->relay = relay;
      marker->event = CreateEventW(NULL, FALSE, FALSE, NULL);
      if (!marker->event)
         goto unavailable;
      marker->wait = CreateThreadpoolWait(vgpuSchedulerWaitComplete, marker, NULL);
      if (!marker->wait)
         goto unavailable;
   }
   D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = { .Info.Type = D3DDDI_MONITORED_FENCE };
   if (FAILED(device->KTCallbacks.pfnCreateSynchronizationObject2Cb(device->hRTDevice.handle, &create)))
      goto unavailable;
   relay->fence = create.hSyncObject;
   relay->timing_enabled = GetEnvironmentVariableW(L"VGPU_D3D12_SCHEDULER_TIMING", option, ARRAYSIZE(option)) == 1 &&
                           option[0] == L'1';
   relay->async_present = GetEnvironmentVariableW(L"VGPU_D3D12_ASYNC_PRESENT_COPY", option,
                                                  ARRAYSIZE(option)) == 1 &&
                          option[0] == L'1';
   TR_LOG("12.SchedulerWait: enabled");
   return;

unavailable:
   fputs("Triton scheduler wait: bridge unavailable, using synchronous drain\n", stderr);
   vgpuSchedulerWaitDestroy(q);
}

BOOL
vgpuSchedulerWaitSubmit(PTRITON12_QUEUE q, UINT64 value)
{
   struct vgpu_scheduler_wait *relay = q->SchedulerWait;
   if (!relay)
      return FALSE;
   AcquireSRWLockExclusive(&relay->lock);
   if (relay->disabled) {
      relay->fallback_disabled++;
      ReleaseSRWLockExclusive(&relay->lock);
      return FALSE;
   }

   struct vgpu_scheduler_marker *marker = NULL;
   for (UINT i = 0; i < relay->marker_count; i++) {
      if (!relay->markers[i].busy) {
         marker = &relay->markers[i];
         break;
      }
   }
   if (!marker) {
      relay->fallback_busy++;
      ReleaseSRWLockExclusive(&relay->lock);
      return FALSE;
   }

   marker->busy = TRUE;
   marker->value = value;
   if (++relay->pending > relay->peak_pending)
      relay->peak_pending = relay->pending;
   ReleaseSRWLockExclusive(&relay->lock);

   vgpu_vk_interop *interop = relay->interop;
   const LONGLONG lock_start = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   const HRESULT locked = interop->lpVtbl->LockCommandQueue(interop, q->pQueue);
   if (FAILED(locked))
      goto unavailable;
   const LONGLONG marker_start = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   const LONG armed = relay->arm(relay->vk_queue, marker->event, NULL, NULL, NULL);
   const LONGLONG unlock_start = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   const HRESULT unlocked = interop->lpVtbl->UnlockCommandQueue(interop, q->pQueue);
   const LONGLONG unlock_end = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   if (armed != 0 || FAILED(unlocked))
      goto unavailable;

   PTRITON12_DEVICE device = q->pDev;
   const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {
      .hContext = q->hKMContext,
      .ObjectCount = 1,
      .ObjectHandleArray = &relay->fence,
      .MonitoredFenceValueArray = &marker->value,
   };
   const LONGLONG wait_start = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   if (FAILED(device->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb(device->hRTDevice.handle, &wait)))
      goto unavailable;
   const LONGLONG registered = relay->timing_enabled ? vgpuSchedulerWaitTicks() : 0;
   AcquireSRWLockExclusive(&relay->lock);
   if (relay->timing_enabled) {
      marker->start = marker_start;
      marker->registered = registered;
      vgpuSchedulerTimingAdd(&relay->queue_lock, marker_start - lock_start);
      vgpuSchedulerTimingAdd(&relay->marker_submit, unlock_start - marker_start);
      vgpuSchedulerTimingAdd(&relay->queue_unlock, unlock_end - unlock_start);
      vgpuSchedulerTimingAdd(&relay->scheduler_wait, registered - wait_start);
   }
   relay->queued++;
   if (value > relay->last_wait)
      relay->last_wait = value;
   const LARGE_INTEGER timeout = { .QuadPart = -50000000LL };
   FILETIME due = { timeout.LowPart, (DWORD)timeout.HighPart };
   SetThreadpoolWait(marker->wait, marker->event, &due);
   ReleaseSRWLockExclusive(&relay->lock);
   return TRUE;

unavailable:
   AcquireSRWLockExclusive(&relay->lock);
   relay->fallback_failed++;
   relay->disabled = TRUE;
   fputs("Triton scheduler wait: arm or WDDM wait failed, using synchronous drain\n", stderr);
   ReleaseSRWLockExclusive(&relay->lock);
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
