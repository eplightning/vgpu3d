/*
 * vgpu D3D10/11 UMD backend for Triton's DDI layer (osy/virtio-win-mesa
 * src/virtio/neptune/triton, MIT).
 *
 * Triton translates the WDDM D3D10/11 DDI onto an in-process ID3D11Device.
 * Upstream that device is Neptune (D3D11 remoted to a modified host); here it
 * is DXVK (dxvk_d3d11.dll + dxvk_dxgi.dll, D3D11 -> Vulkan) running on the
 * Venus Vulkan ICD of the same adapter, so the host stays stock QEMU.
 *
 * This file provides the handful of Neptune symbols the Triton D3D10/11 files
 * link against, including cross-process sharing (tritonSharedBridge*).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <evntprov.h>
#include <d3d12.h>
#include <ntstatus.h>

#include "triton.h" /* windows, winternl, d3dkmthk, d3d10umddi, d3d11_3/4, dxgiddi */
#include "triton_log.h"
#include "tritonSharedBridge.h"
#include "npt_env.h"
#include "virtio-gpu/virgl_hw.h"
#include "vgpu_blt.h"
#include "vgpu_blt_pixels.h"
#include "vgpu_fence_relay.h"
#include "vgpu_modules.h"
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include "vgpu_blt_convert.h"

static HMODULE g_self;
/* These private libraries are retained by the UMD's device factories.
 * The Vulkan ICD, in contrast, belongs to the individual Vulkan device. */
static HMODULE g_dxvk_d3d11;
static HMODULE g_vkd3d_core;
static INIT_ONCE present_trace_once = INIT_ONCE_STATIC_INIT;
static REGHANDLE present_trace_provider;
static const GUID present_trace_guid =
   {0x44174f85, 0xa3cd, 0x4358, {0x98, 0x3a, 0x93, 0x98, 0x83, 0x31, 0xfb, 0x78}};

static BOOL CALLBACK
vgpu_register_present_trace(PINIT_ONCE once, PVOID param, PVOID *context)
{
   (void)once;
   (void)param;
   (void)context;
   return EventRegister(&present_trace_guid, NULL, NULL, &present_trace_provider) == ERROR_SUCCESS;
}

BOOL
vgpuPresentTraceEnabled(void)
{
   return InitOnceExecuteOnce(&present_trace_once, vgpu_register_present_trace, NULL, NULL) &&
          EventProviderEnabled(present_trace_provider, 4, 0);
}

void
vgpuPresentTrace(const WCHAR *format, ...)
{
   WCHAR text[512];
   va_list args;
   va_start(args, format);
   int length = _vsnwprintf_s(text, ARRAYSIZE(text), _TRUNCATE, format, args);
   va_end(args);
   if (length >= 0)
      EventWriteString(present_trace_provider, 4, 0, text);
}

static INIT_ONCE dwm_fence_trace_once = INIT_ONCE_STATIC_INIT;
static BOOL dwm_fence_trace_process;
static LONG dwm_fence_trace_next_id;

static BOOL CALLBACK
vgpu_detect_dwm(PINIT_ONCE once, PVOID param, PVOID *context)
{
   WCHAR path[MAX_PATH];
   const DWORD size = GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
   if (size && size < ARRAYSIZE(path)) {
      const WCHAR *name = wcsrchr(path, L'\\');
      dwm_fence_trace_process = _wcsicmp(name ? name + 1 : path, L"dwm.exe") == 0;
   }
   return TRUE;
}

void
vgpuDwmFenceTraceInit(PTRITON_DEVICE device)
{
   if (InitOnceExecuteOnce(&dwm_fence_trace_once, vgpu_detect_dwm, NULL, NULL) && dwm_fence_trace_process) {
      device->dwmFenceTraceId = InterlockedIncrement(&dwm_fence_trace_next_id);
      vgpuPresentTraceEnabled();
   }
}

void
vgpuD3D11TraceToken(PTRITON_DEVICE device, BOOL acquire, BOOL resource, BOOL token)
{
   if (device->explicitFenceTrace) {
      LARGE_INTEGER qpc;
      QueryPerformanceCounter(&qpc);
      fprintf(stderr, "Triton fence DDI: %s resource=%d token=%d ctx=%p qpc=%lld\n",
              acquire ? "acquire" : "release", resource, token, device->hKMContext, qpc.QuadPart);
   }
   if (!device->dwmFenceTraceId)
      return;

   const enum triton_dwm_fence_call call = acquire
      ? (resource ? TRITON_DWM_FENCE_RESOURCE_ACQUIRE : TRITON_DWM_FENCE_ACQUIRE)
      : (resource ? TRITON_DWM_FENCE_RESOURCE_RELEASE : TRITON_DWM_FENCE_RELEASE);
   if (token)
      tritonDwmFenceTraceCount(device, call);
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"DwmFenceToken device=%ld acquire=%d resource=%d token=%d ctx=%p",
                       device->dwmFenceTraceId, acquire, resource, token, device->hKMContext);
}

void
vgpuDwmFenceTraceReport(PTRITON_DEVICE device)
{
   if (!vgpuPresentTraceEnabled())
      return;

   const DWORD now = GetTickCount();
   const DWORD last = InterlockedCompareExchange(&device->dwmFenceTraceLast, 0, 0);
   if (now - last < 1000 ||
       (DWORD)InterlockedCompareExchange(&device->dwmFenceTraceLast, now, last) != last)
      return;

   LONG calls[TRITON_DWM_FENCE_CALL_COUNT];
   for (unsigned i = 0; i < ARRAYSIZE(calls); ++i)
      calls[i] = InterlockedExchange(&device->dwmFenceTraceCalls[i], 0);

   vgpuPresentTrace(L"DwmFence device=%ld interval_ms=%lu explicit=%d present=%ld flush=%ld "
                    L"acquire_anonymous=%ld acquire_resource=%ld release_anonymous=%ld release_resource=%ld shared_gate=%ld "
                    L"draw=%ld draw_device=%ld draw_bound=%ld dispatch=%ld dispatch_device=%ld dispatch_bound=%ld "
                    L"history=%d history_inbound=%ld resolve=%ld",
                    device->dwmFenceTraceId, last ? now - last : 0, device->explicitFenceEnabled,
                    calls[TRITON_DWM_FENCE_PRESENT], calls[TRITON_DWM_FENCE_FLUSH],
                    calls[TRITON_DWM_FENCE_ACQUIRE], calls[TRITON_DWM_FENCE_RESOURCE_ACQUIRE],
                    calls[TRITON_DWM_FENCE_RELEASE], calls[TRITON_DWM_FENCE_RESOURCE_RELEASE],
                    calls[TRITON_DWM_FENCE_SHARED_GATE], calls[TRITON_DWM_FENCE_DRAW],
                    calls[TRITON_DWM_FENCE_DRAW_SHARED_DEVICE], calls[TRITON_DWM_FENCE_DRAW_SHARED_BOUND],
                    calls[TRITON_DWM_FENCE_DISPATCH], calls[TRITON_DWM_FENCE_DISPATCH_SHARED_DEVICE],
                    calls[TRITON_DWM_FENCE_DISPATCH_SHARED_BOUND],
                    device->sharedOrderResolveHistory, calls[TRITON_DWM_FENCE_HISTORY_INBOUND],
                    calls[TRITON_DWM_FENCE_RESOLVE]);
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD fdwReason, LPVOID lpvReserved)
{
   if (fdwReason == DLL_PROCESS_ATTACH) {
      g_self = hInst;
      DisableThreadLibraryCalls(hInst);
      TR_LOG("vgpu UMD (Triton DDI + DXVK) DLL_PROCESS_ATTACH");
   } else if (fdwReason == DLL_PROCESS_DETACH && !lpvReserved && present_trace_provider) {
      EventUnregister(present_trace_provider);
   }
   return TRUE;
}

/* ---- env / host workarounds ---------------------------------------------- */

struct npt_env npt_env;

void
npt_env_init(void)
{
}

/* DXVK on Venus needs none of Neptune's per-host-backend shader rewrites. */
uint32_t
npt_host_workaround_flags(void)
{
   return 0;
}

/* ---- device factory ------------------------------------------------------ */

typedef HRESULT(WINAPI *PFN_D3D11_CREATE_DEVICE_DXVK)(
   IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
   UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

/* The WOW64 (32-bit) UMD uses its own DXVK pair in the same DriverStore folder. */
#ifdef _WIN64
#define VGPU_DXVK_D3D11 L"dxvk_d3d11.dll"
#else
#define VGPU_DXVK_D3D11 L"dxvk32_d3d11.dll"
#endif

static HMODULE
vgpu_sibling(const WCHAR *name, BOOL load)
{
   WCHAR path[MAX_PATH];
   DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
   if (!n || n >= ARRAYSIZE(path))
      return NULL;
   while (n && path[n - 1] != L'\\')
      n--;
   if (!n)
      return NULL;
   path[n] = 0;
   if (n + wcslen(name) >= ARRAYSIZE(path))
      return NULL;
   wcscat(path, name);
   if (!load)
      return GetModuleHandleW(path);
   HMODULE mod = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
   if (!mod)
      TR_LOG("vgpu: loading %ls failed (%lu)", name, GetLastError());
   return mod;
}

static PFN_D3D11_CREATE_DEVICE_DXVK
vgpu_dxvk_create_device(void)
{
   static PFN_D3D11_CREATE_DEVICE_DXVK pfn;
   static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
   BOOL pending;

   if (!InitOnceBeginInitialize(&once, 0, &pending, NULL))
      return NULL;
   if (pending) {
      HMODULE dxvk = vgpu_sibling(VGPU_DXVK_D3D11, TRUE);
      if (dxvk)
         pfn = (PFN_D3D11_CREATE_DEVICE_DXVK)(void *)GetProcAddress(dxvk, "D3D11CreateDevice");
      if (pfn)
         g_dxvk_d3d11 = dxvk;
      InitOnceComplete(&once, pfn ? 0 : INIT_ONCE_INIT_FAILED, NULL);
   }
   return pfn;
}

static HRESULT vgpu_select_adapter(LUID luid, IDXGIAdapter **out);

HRESULT
npt_d3d11_create_device_internal(LUID luid,
                                 D3D_DRIVER_TYPE DriverType,
                                 HMODULE Software,
                                 UINT Flags,
                                 const D3D_FEATURE_LEVEL *pFeatureLevels,
                                 UINT FeatureLevels,
                                 UINT SDKVersion,
                                 ID3D11Device **ppDevice,
                                 D3D_FEATURE_LEVEL *pFeatureLevel,
                                 ID3D11DeviceContext **ppImmediateContext)
{
   (void)DriverType;
   (void)Software;

   PFN_D3D11_CREATE_DEVICE_DXVK create = vgpu_dxvk_create_device();
   if (!create)
      return E_FAIL;

   IDXGIAdapter *adapter = NULL;
   HRESULT hr = vgpu_select_adapter(luid, &adapter);
   if (FAILED(hr))
      return hr;
   Flags &= ~D3D11_CREATE_DEVICE_DEBUG;
   hr = create(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, Flags, pFeatureLevels,
               FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
   IDXGIAdapter_Release(adapter);
   if (FAILED(hr))
      TR_LOG("vgpu: DXVK D3D11CreateDevice failed 0x%08lx", hr);
   return hr;
}

/* D3D12: vkd3d-proton's d3d12core, loaded in-process like DXVK, creates the
 * ID3D12Device that Triton's D3D12 DDI layer drives.  Its Agility-SDK entry
 * point D3D12GetInterface hands out the device factory. */
#ifdef _WIN64
#define VGPU_VKD3D_CORE L"vkd3d_d3d12core.dll"
#define VGPU_DXVK_DXGI L"dxvk_dxgi.dll"
#else
#define VGPU_VKD3D_CORE L"vkd3d32_d3d12core.dll"
#define VGPU_DXVK_DXGI L"dxvk32_dxgi.dll"
#endif

/* ID3D12DeviceFactory (Agility SDK; not in the MinGW headers) */
typedef struct vgpu_d3d12_device_factory vgpu_d3d12_device_factory;
typedef struct {
   HRESULT(STDMETHODCALLTYPE *QueryInterface)(vgpu_d3d12_device_factory *, REFIID, void **);
   ULONG(STDMETHODCALLTYPE *AddRef)(vgpu_d3d12_device_factory *);
   ULONG(STDMETHODCALLTYPE *Release)(vgpu_d3d12_device_factory *);
   HRESULT(STDMETHODCALLTYPE *InitializeFromGlobalState)(vgpu_d3d12_device_factory *);
   HRESULT(STDMETHODCALLTYPE *ApplyToGlobalState)(vgpu_d3d12_device_factory *);
   HRESULT(STDMETHODCALLTYPE *SetFlags)(vgpu_d3d12_device_factory *, UINT);
   UINT(STDMETHODCALLTYPE *GetFlags)(vgpu_d3d12_device_factory *);
   HRESULT(STDMETHODCALLTYPE *GetConfigurationInterface)(vgpu_d3d12_device_factory *, REFCLSID, REFIID, void **);
   HRESULT(STDMETHODCALLTYPE *EnableExperimentalFeatures)(vgpu_d3d12_device_factory *, UINT, const IID *, void *, UINT *);
   HRESULT(STDMETHODCALLTYPE *CreateDevice)(vgpu_d3d12_device_factory *, IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
} vgpu_d3d12_device_factory_vtbl;
struct vgpu_d3d12_device_factory {
   const vgpu_d3d12_device_factory_vtbl *lpVtbl;
};
static const GUID vgpu_CLSID_D3D12DeviceFactory = { 0x114863bf, 0xc386, 0x4aee, { 0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55 } };
static const GUID vgpu_IID_ID3D12DeviceFactory = { 0x61f307d3, 0xd34e, 0x4e7c, { 0x83, 0x74, 0x3b, 0xa4, 0xde, 0x23, 0xcc, 0xcb } };

typedef HRESULT(WINAPI *PFN_D3D12_GET_INTERFACE_VGPU)(REFCLSID, REFIID, void **);
typedef HRESULT(WINAPI *PFN_CREATE_DXGI_FACTORY1_VGPU)(REFIID, void **);
typedef HRESULT(WINAPI *PFN_CREATE_LUID_FACTORY_VGPU)(const LUID *, REFIID, void **);

static HRESULT
vgpu_select_adapter(LUID luid, IDXGIAdapter **out)
{
   static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
   static PFN_CREATE_DXGI_FACTORY1_VGPU create_factory;
   static PFN_CREATE_LUID_FACTORY_VGPU create_for_luid;
   BOOL pending;
   *out = NULL;
   if (!InitOnceBeginInitialize(&once, 0, &pending, NULL))
      return E_FAIL;
   if (pending) {
      HMODULE dxgi = vgpu_sibling(VGPU_DXVK_DXGI, TRUE);
      if (dxgi) {
         create_factory = (void *)GetProcAddress(dxgi, "CreateDXGIFactory1");
         create_for_luid = (void *)GetProcAddress(dxgi, "vgpuCreateDXGIFactoryForLuid");
      }
      InitOnceComplete(&once, create_factory ? 0 : INIT_ONCE_INIT_FAILED, NULL);
   }
   if (!create_factory)
      return E_NOINTERFACE;

   IDXGIFactory1 *factory = NULL;
   HRESULT hr = create_for_luid && (luid.LowPart || luid.HighPart)
      ? create_for_luid(&luid, &IID_IDXGIFactory1, (void **)&factory)
      : create_factory(&IID_IDXGIFactory1, (void **)&factory);
   if (FAILED(hr))
      return hr;
   for (UINT i = 0; ; ++i) {
      IDXGIAdapter *adapter = NULL;
      hr = IDXGIFactory1_EnumAdapters(factory, i, &adapter);
      if (FAILED(hr))
         break;
      DXGI_ADAPTER_DESC desc;
      if ((!luid.LowPart && !luid.HighPart) ||
          (SUCCEEDED(IDXGIAdapter_GetDesc(adapter, &desc)) &&
           desc.AdapterLuid.LowPart == luid.LowPart && desc.AdapterLuid.HighPart == luid.HighPart)) {
         *out = adapter;
         break;
      }
      IDXGIAdapter_Release(adapter);
   }
   IDXGIFactory1_Release(factory);
   if (!*out)
      TR_LOG("vgpu: DXVK adapter %08lx:%08lx unavailable hr=0x%08lx", luid.HighPart, luid.LowPart, hr);
   return hr;
}

HRESULT
npt_d3d12_create_device_internal(LUID luid, D3D_FEATURE_LEVEL MinimumFeatureLevel,
                                 REFIID riid, void **ppDevice)
{
   static PFN_D3D12_GET_INTERFACE_VGPU get_interface;
   static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
   BOOL pending;

   if (!ppDevice)
      return E_POINTER;
   *ppDevice = NULL;
   if (!InitOnceBeginInitialize(&once, 0, &pending, NULL))
      return E_FAIL;
   if (pending) {
      HMODULE core = vgpu_sibling(VGPU_VKD3D_CORE, TRUE);
      if (core)
         get_interface = (PFN_D3D12_GET_INTERFACE_VGPU)(void *)GetProcAddress(core, "D3D12GetInterface");
      if (get_interface)
         g_vkd3d_core = core;
      InitOnceComplete(&once, get_interface ? 0 : INIT_ONCE_INIT_FAILED, NULL);
   }
   if (!get_interface)
      return E_FAIL;

   IDXGIAdapter *adapter = NULL;
   HRESULT hr = vgpu_select_adapter(luid, &adapter);
   if (FAILED(hr))
      return hr;

   vgpu_d3d12_device_factory *factory = NULL;
   hr = get_interface(&vgpu_CLSID_D3D12DeviceFactory, &vgpu_IID_ID3D12DeviceFactory, (void **)&factory);
   if (SUCCEEDED(hr)) {
      hr = factory->lpVtbl->CreateDevice(factory, (IUnknown *)adapter,
                                         MinimumFeatureLevel, riid, ppDevice);
      factory->lpVtbl->Release(factory);
   }
   if (adapter)
      IDXGIAdapter_Release(adapter);
   if (FAILED(hr))
      TR_LOG("vgpu: vkd3d-proton D3D12 device creation failed 0x%08lx", hr);
   return hr;
}

/* ---- adapter probe ------------------------------------------------------- */

void
tritonSharedBridgeAdapterProbe(struct triton_adapter_probe *out)
{
   /* Only loaded for our adapter (INF UserModeDriverName); its KMD is the
    * WDDM2 viogpu3d.  The "host" is the in-process DXVK / vkd3d-proton pair:
    * vkd3d-proton is a D3D12 backend that consumes DXIL (SM 6.x) through
    * dxil-spirv. */
   *out = (struct triton_adapter_probe){
      .viogpu = true,
      .wddm2 = true,
      .host_ok = true,
      .caps_flags = TRITON_HOSTCAP_D3D12 | TRITON_HOSTCAP_DXIL,
   };
}

/* ---- cross-process sharing --------------------------------------------- */

/* The runtime allocation retains the Venus blob. Consumers open the
 * original exporter's KMT share stored in the opaque modifier field. */

static const GUID vgpu_IID_IDXGIResource =
   { 0x035f3ab4, 0x482e, 0x4e50, { 0xb4, 0x1f, 0x8a, 0x7f, 0x8b, 0xd8, 0x96, 0x0b } };
static const GUID vgpu_IID_IDXGIVkInteropDevice1 =
   { 0xe2ef5fa5, 0xdc21, 0x4af7, { 0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x24 } };

/* IDXGIVkInteropDevice1 (DXVK dxgi_interfaces.h + vgpu patch), C vtable */
typedef struct vgpu_interop vgpu_interop;
struct vgpu_interop_vtbl {
   HRESULT(STDMETHODCALLTYPE *QueryInterface)(vgpu_interop *, REFIID, void **);
   ULONG(STDMETHODCALLTYPE *AddRef)(vgpu_interop *);
   ULONG(STDMETHODCALLTYPE *Release)(vgpu_interop *);
   void (STDMETHODCALLTYPE *GetVulkanHandles)(vgpu_interop *, VkInstance *, VkPhysicalDevice *, VkDevice *);
   void (STDMETHODCALLTYPE *GetSubmissionQueue)(vgpu_interop *, VkQueue *, uint32_t *);
   void *TransitionSurfaceLayout;
   void (STDMETHODCALLTYPE *FlushRenderingCommands)(vgpu_interop *);
   void (STDMETHODCALLTYPE *LockSubmissionQueue)(vgpu_interop *);
   void (STDMETHODCALLTYPE *ReleaseSubmissionQueue)(vgpu_interop *);
   void *GetSubmissionQueue1;
   void *CreateTexture2DFromVkImage;
   HRESULT(STDMETHODCALLTYPE *CreateTexture2DFromSharedHandle)(vgpu_interop *,
                                                              const D3D11_TEXTURE2D_DESC1 *,
                                                              HANDLE, ID3D11Texture2D **);
};
struct vgpu_interop {
   const struct vgpu_interop_vtbl *lpVtbl;
};

/* The keyed mutex's WDDM signal and wait sit on hKMContext. DXVK records
 * accesses on another queue, so each participating access needs both edges. */
struct vgpu_shared_order {
   vgpu_interop *interop;
   VkQueue queue;
   D3DKMT_HANDLE outer;
   uint32_t inner;
   UINT64 value;
   LONG (WINAPI *close)(VkQueue, uint32_t);
   LONG (WINAPI *signal)(VkQueue, uint32_t, uint64_t);
};

#define VGPU_SHARED_ORDER_WAIT_MS 3000

static BOOL vgpu_explicit_fence_outer_wait(PTRITON_DEVICE pD, HANDLE context, struct triton_fence_input *input);

static BOOL
vgpu_shared_order_error(PTRITON_DEVICE pD, const char *stage, HRESULT hr)
{
   if (!pD->sharedOrderFailed)
      fprintf(stderr, "Triton shared order: %s failed hr=0x%08lx\n", stage, hr);
   if (!pD->sharedOrderFailed && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Shared order failed stage=%hs hr=0x%08lx", stage, hr);
   pD->sharedOrderFailed = TRUE;
   tritonSetError(pD, D3DDDIERR_DEVICEREMOVED);
   return FALSE;
}

BOOL
vgpuSharedOrderBegin(PTRITON_DEVICE pD)
{
   tritonDwmFenceTraceCount(pD, TRITON_DWM_FENCE_SHARED_GATE);
   if (pD->sharedOrderFailed)
      return FALSE;
   if (pD->explicitFenceEnabled)
      return vgpu_explicit_fence_outer_wait(pD, pD->hKMContext, &pD->sharedInput);
   if (!pD->hKMContext || !pD->KTCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb)
      return vgpu_shared_order_error(pD, "outer context", E_NOINTERFACE);

   HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
   if (!event)
      return vgpu_shared_order_error(pD, "outer event", HRESULT_FROM_WIN32(GetLastError()));

   D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 signal = {
      .Flags.EnqueueCpuEvent = 1,
      .BroadcastContextCount = 1,
      .BroadcastContextArray = &pD->hKMContext,
      .CpuEventHandle = event,
   };
   EnterCriticalSection(&pD->kmCtxLock);
   HRESULT hr = pD->KTCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb(pD->hRTDevice.handle, &signal);
   LeaveCriticalSection(&pD->kmCtxLock);

   if (SUCCEEDED(hr)) {
      const DWORD waited = WaitForSingleObject(event, VGPU_SHARED_ORDER_WAIT_MS);
      if (waited == WAIT_TIMEOUT)
         hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
      else if (waited != WAIT_OBJECT_0)
         hr = HRESULT_FROM_WIN32(GetLastError());
   }
   CloseHandle(event);
   if (SUCCEEDED(hr))
      hr = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
   if (FAILED(hr))
      return vgpu_shared_order_error(pD, "outer wait", hr);
   if (!pD->sharedOrderOuterLogged) {
      pD->sharedOrderOuterLogged = TRUE;
      fputs("Triton shared order: outer wait passed\n", stderr);
   }
   return TRUE;
}

void
vgpuSharedOrderDestroy(PTRITON_DEVICE pD)
{
   struct vgpu_shared_order *order = pD->sharedOrder;
   if (!order)
      return;
   pD->sharedOrder = NULL;
   if (order->inner)
      order->close(order->queue, order->inner);
   if (order->outer) {
      D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = order->outer };
      const HRESULT hr = pD->KTCallbacks.pfnDestroySynchronizationObjectCb(pD->hRTDevice.handle, &destroy);
      if (FAILED(hr))
         TR_LOG("shared order: destroy fence failed 0x%08lx", hr);
   }
   if (order->interop)
      order->interop->lpVtbl->Release(order->interop);
   HeapFree(GetProcessHeap(), 0, order);
}

static FARPROC
vgpu_shared_order_export(HMODULE module, const char *name, const char *x86_name)
{
   FARPROC proc = GetProcAddress(module, name);
   return proc ? proc : GetProcAddress(module, x86_name);
}

static HMODULE
vgpu_queue_icd(VkInstance instance, VkDevice device)
{
   HMODULE loader = GetModuleHandleW(L"vulkan-1.dll"), icd;
   PFN_vkGetInstanceProcAddr gipa = loader ? (void *)GetProcAddress(loader, "vkGetInstanceProcAddr") : NULL;
   PFN_vkGetDeviceProcAddr gdpa = gipa ? (void *)gipa(instance, "vkGetDeviceProcAddr") : NULL;
   PFN_vkVoidFunction submit = gdpa ? gdpa(device, "vkQueueSubmit") : NULL;
   if (!submit || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     (LPCWSTR)submit, &icd))
      return NULL;
   return icd;
}

HMODULE
vgpuVkd3dModule(void)
{
   return g_vkd3d_core;
}

HMODULE
vgpuDeviceModule(VkInstance instance, VkDevice device)
{
   /* During a live switch both DriverStore generations may be loaded.
    * The layout override is thread-local within the ICD creating the image.
    * A layer can own vkQueueSubmit, so fall back to the package path. */
   HMODULE owner = vgpu_queue_icd(instance, device);
#ifdef _WIN64
   const WCHAR *name = L"vulkan_virtio.dll";
#else
   const WCHAR *name = L"vulkan_virtio32.dll";
#endif
   BOOL direct = owner && vgpu_shared_order_export(owner, "vgpuVenusFlip14", "vgpuVenusFlip14@24");
   HMODULE module = direct ? owner : vgpu_sibling(name, FALSE);
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Venus module found=%d direct=%d sibling=%d basenameMatch=%d",
                       module != NULL, direct, module && module == vgpu_sibling(name, FALSE),
                       module && module == GetModuleHandleW(name));
   return module;
}

/* A Vulkan layer may own vkQueueSubmit and wrap the queue handle. In that
 * case query the underlying driver through the loader with the public
 * physical device, never pass the wrapped queue to the private ICD ABI. */
static uint32_t
vgpu_layered_driver(VkInstance instance, VkPhysicalDevice physical)
{
   HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
   PFN_vkGetInstanceProcAddr gipa = loader ? (void *)GetProcAddress(loader, "vkGetInstanceProcAddr") : NULL;
   PFN_vkGetPhysicalDeviceProperties2 get_props =
      gipa ? (void *)gipa(instance, "vkGetPhysicalDeviceProperties2") : NULL;
   if (!get_props)
      return 0;

   VkPhysicalDeviceDriverProperties driver = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
   VkPhysicalDeviceLayeredApiVulkanPropertiesKHR vk = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_VULKAN_PROPERTIES_KHR,
      .properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver },
   };
   VkPhysicalDeviceLayeredApiPropertiesKHR layer = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_PROPERTIES_KHR, .pNext = &vk,
   };
   VkPhysicalDeviceLayeredApiPropertiesListKHR list = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_API_PROPERTIES_LIST_KHR,
      .layeredApiCount = 1, .pLayeredApis = &layer,
   };
   VkPhysicalDeviceProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &list,
   };
   get_props(physical, &props);
   return list.layeredApiCount && layer.layeredAPI == VK_PHYSICAL_DEVICE_LAYERED_API_VULKAN_KHR
      ? driver.driverID : 0;
}

typedef BOOL (WINAPI *vgpu_flip_layout_fn)(UINT, UINT, UINT64, UINT64);

static vgpu_flip_layout_fn
vgpu_flip_entry(HMODULE icd)
{
   return icd ? (void *)vgpu_shared_order_export(icd, "vgpuVenusFlip14", "vgpuVenusFlip14@24") : NULL;
}

static vgpu_flip_layout_fn
vgpu_typeless_entry(HMODULE icd)
{
   return icd ? (void *)vgpu_shared_order_export(icd, "vgpuVenusFlip14Typeless",
                                                 "vgpuVenusFlip14Typeless@24") : NULL;
}

BOOL
vgpuTypelessLayout(HMODULE icd, UINT width, UINT height)
{
   vgpu_flip_layout_fn entry = vgpu_typeless_entry(icd);
   return entry && entry(width, height, 0, 0);
}

BOOL
vgpuSharedLayout12(HMODULE icd, UINT width, UINT height)
{
   vgpu_flip_layout_fn entry = vgpu_flip_entry(icd);
   return entry && entry(width, height, 0, 0);
}

BOOL
vgpuFlipLayout(HMODULE icd, UINT width, UINT height, UINT64 pitch, UINT64 offset)
{
   vgpu_flip_layout_fn entry = vgpu_flip_entry(icd);
   BOOL used = entry && entry(width, height, pitch, offset);
   if (!width && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Flip11 create nv14=%d", used);
   return used;
}

BOOL
vgpuNeedsPrivateFlipTargets(PTRITON_DEVICE pD)
{
   vgpu_interop *interop;
   if (FAILED(ID3D11Device1_QueryInterface(pD->pDev1, &vgpu_IID_IDXGIVkInteropDevice1, (void **)&interop)))
      return FALSE;

   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice device;
   VkQueue queue;
   uint32_t family;
   interop->lpVtbl->GetVulkanHandles(interop, &instance, &physical, &device);
   interop->lpVtbl->GetSubmissionQueue(interop, &queue, &family);
   interop->lpVtbl->Release(interop);

   HMODULE icd = vgpuDeviceModule(instance, device);
   pD->Km.VenusModule = icd;
   uint32_t (WINAPI *info)(VkQueue, BOOL *) = icd ?
      (void *)vgpu_shared_order_export(icd, "vgpuVenusQueryRenderer", "vgpuVenusQueryRenderer@8") : NULL;
   BOOL upload = FALSE;
   BOOL direct = queue && icd && icd == vgpu_queue_icd(instance, device);
   uint32_t driver = info ? info(direct ? queue : VK_NULL_HANDLE, &upload) : 0;
   if (info && !driver)
      driver = vgpu_layered_driver(instance, physical);
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Flip11 device driverID=%u wsiUpload=%d directICD=%d info=%d",
                       driver, upload, direct, !!info);
   return driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY && !upload;
}

static BOOL
vgpu_shared_order_init(PTRITON_DEVICE pD)
{
   pD->sharedOrderRelayTried = TRUE;
   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   PFND3DKMT_SHAREOBJECTS share = gdi ? (void *)GetProcAddress(gdi, "D3DKMTShareObjects") : NULL;
   if (!share || !pD->KTCallbacks.pfnCreateSynchronizationObject2Cb ||
       !pD->KTCallbacks.pfnDestroySynchronizationObjectCb ||
       !pD->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb)
      return FALSE;

   struct vgpu_shared_order *order = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*order));
   if (!order)
      return FALSE;
   pD->sharedOrder = order;

   if (FAILED(ID3D11Device1_QueryInterface(pD->pDev1, &vgpu_IID_IDXGIVkInteropDevice1, (void **)&order->interop)))
      goto fail;
   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice device;
   uint32_t family;
   order->interop->lpVtbl->GetVulkanHandles(order->interop, &instance, &physical, &device);
   order->interop->lpVtbl->GetSubmissionQueue(order->interop, &order->queue, &family);
   if (!order->queue)
      goto fail;

   HMODULE icd = vgpu_queue_icd(instance, device);
   if (!icd)
      goto fail;

   LONG (WINAPI *open)(VkQueue, HANDLE, uint32_t *) =
      (void *)vgpu_shared_order_export(icd, "vgpuVenusOpenQueueFence", "vgpuVenusOpenQueueFence@12");
   order->close = (void *)vgpu_shared_order_export(icd, "vgpuVenusCloseQueueFence", "vgpuVenusCloseQueueFence@8");
   order->signal = (void *)vgpu_shared_order_export(icd, "vgpuVenusSignalQueueFence", "vgpuVenusSignalQueueFence@16");
   if (!open || !order->close || !order->signal)
      goto fail;

   D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {
      .Info.Type = D3DDDI_MONITORED_FENCE,
      .Info.Flags.Shared = 1,
      .Info.Flags.NtSecuritySharing = 1,
   };
   if (FAILED(pD->KTCallbacks.pfnCreateSynchronizationObject2Cb(pD->hRTDevice.handle, &create)))
      goto fail;
   order->outer = create.hSyncObject;

   HANDLE shared = NULL;
   OBJECT_ATTRIBUTES attributes = { .Length = sizeof(attributes) };
   if (share(1, &order->outer, &attributes, STANDARD_RIGHTS_READ | D3DDDI_SYNC_OBJECT_SIGNAL, &shared))
      goto fail;
   const LONG status = open(order->queue, shared, &order->inner);
   CloseHandle(shared);
   if (!status)
      return TRUE;
fail:
   vgpuSharedOrderDestroy(pD);
   return FALSE;
}

static BOOL
vgpu_shared_order_relay(PTRITON_DEVICE pD)
{
   if (!pD->sharedOrderRelayTried && !vgpu_shared_order_init(pD))
      return FALSE;
   struct vgpu_shared_order *order = pD->sharedOrder;
   if (!order)
      return FALSE;

   const UINT64 value = ++order->value;
   order->interop->lpVtbl->FlushRenderingCommands(order->interop);
   order->interop->lpVtbl->LockSubmissionQueue(order->interop);
   const LONG status = order->signal(order->queue, order->inner, value);
   order->interop->lpVtbl->ReleaseSubmissionQueue(order->interop);
   if (status) {
      fprintf(stderr, "Triton shared order: relay signal failed status=0x%08lx\n", status);
      return FALSE;
   }

   D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {
      .hContext = pD->hKMContext,
      .ObjectCount = 1,
      .ObjectHandleArray = &order->outer,
      .MonitoredFenceValueArray = &value,
   };
   EnterCriticalSection(&pD->kmCtxLock);
   HRESULT hr = pD->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb(pD->hRTDevice.handle, &wait);
   LeaveCriticalSection(&pD->kmCtxLock);
   if (FAILED(hr)) {
      fprintf(stderr, "Triton shared order: relay wait failed hr=0x%08lx\n", hr);
      return FALSE;
   }
   if (value == 1)
      fputs("Triton shared order: inner marker relayed\n", stderr);
   return TRUE;
}

void
vgpuSharedOrderEnd(PTRITON_DEVICE pD)
{
   if (pD->sharedOrderFailed)
      return;
   if (pD->explicitFenceEnabled) {
      vgpuExplicitFenceFlush(pD);
      return;
   }
   if (!pD->sharedOrderRelayDisabled && vgpu_shared_order_relay(pD))
      return;
   if (!pD->sharedOrderRelayDisabled) {
      pD->sharedOrderRelayDisabled = TRUE;
      fputs("Triton shared order: using bounded inner GPU drain\n", stderr);
   }

   D3D11_QUERY_DESC desc = { .Query = D3D11_QUERY_EVENT };
   ID3D11Query *query = NULL;
   HRESULT hr = ID3D11Device1_CreateQuery(pD->pDev1, &desc, &query);
   if (SUCCEEDED(hr)) {
      ID3D11DeviceContext1_End(pD->pCtx1, (ID3D11Asynchronous *)query);
      ID3D11DeviceContext1_Flush(pD->pCtx1);
      const ULONGLONG deadline = GetTickCount64() + VGPU_SHARED_ORDER_WAIT_MS;
      do {
         hr = ID3D11DeviceContext1_GetData(pD->pCtx1, (ID3D11Asynchronous *)query, NULL, 0,
                                          D3D11_ASYNC_GETDATA_DONOTFLUSH);
         if (hr != S_FALSE)
            break;
         Sleep(1);
      } while (GetTickCount64() < deadline);
      ID3D11Query_Release(query);
   }
   if (hr != S_OK)
      vgpu_shared_order_error(pD, "inner drain", hr);
}

LUID
vgpuRelayAdapterLuid(HANDLE adapter, const D3DDDI_ADAPTERCALLBACKS *callbacks)
{
   LUID luid = {0};
   if (callbacks && callbacks->pfnQueryAdapterInfoCb) {
      VIOGPU_ADAPTERINFO info = {0};
      const D3DDDICB_QUERYADAPTERINFO query = { .pPrivateDriverData = &info, .PrivateDriverDataSize = sizeof(info) };
      if (SUCCEEDED(callbacks->pfnQueryAdapterInfoCb(adapter, &query)) && info.IamVioGPU == VIOGPU_IAM)
         luid = info.AdapterLuid;
   }
   return luid;
}

HRESULT
vgpuFenceSignalerInit(struct vgpu_fence_signaler *signaler, LUID adapter_luid,
                     D3DKMT_HANDLE wait_fence, BOOL log)
{
   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   if (!gdi)
      return E_NOINTERFACE;

   PFND3DKMT_OPENADAPTERFROMLUID open_adapter = (void *)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
   PFND3DKMT_CREATEDEVICE create_device = (void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
   PFND3DKMT_SHAREOBJECTS share = (void *)GetProcAddress(gdi, "D3DKMTShareObjects");
   PFND3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 open_sync = (void *)GetProcAddress(gdi, "D3DKMTOpenSyncObjectFromNtHandle2");
   signaler->close_adapter = (void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
   signaler->destroy_device = (void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
   signaler->destroy_sync = (void *)GetProcAddress(gdi, "D3DKMTDestroySynchronizationObject");
   signaler->signal_cpu = (void *)GetProcAddress(gdi, "D3DKMTSignalSynchronizationObjectFromCpu");
   if (!open_adapter || !create_device || !share || !open_sync ||
       !signaler->close_adapter || !signaler->destroy_device || !signaler->destroy_sync || !signaler->signal_cpu)
      return E_NOINTERFACE;

   D3DKMT_OPENADAPTERFROMLUID adapter = { .AdapterLuid = adapter_luid };
   NTSTATUS status = open_adapter(&adapter);
   if (log)
      fprintf(stderr, "Triton private fence relay: OpenAdapterFromLuid status=0x%08lx\n", (unsigned long)status);
   if (status < 0)
      return HRESULT_FROM_NT(status);
   signaler->adapter = adapter.hAdapter;

   D3DKMT_CREATEDEVICE device = { .hAdapter = adapter.hAdapter };
   status = create_device(&device);
   if (log)
      fprintf(stderr, "Triton private fence relay: CreateDevice status=0x%08lx\n", (unsigned long)status);
   if (status < 0)
      return HRESULT_FROM_NT(status);
   signaler->device = device.hDevice;

   HANDLE shared = NULL;
   OBJECT_ATTRIBUTES attributes = { .Length = sizeof(attributes) };
   status = share(1, &wait_fence, &attributes,
                  STANDARD_RIGHTS_READ | D3DDDI_SYNC_OBJECT_SIGNAL, &shared);
   if (log)
      fprintf(stderr, "Triton private fence relay: ShareObjects status=0x%08lx\n", (unsigned long)status);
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
   if (log)
      fprintf(stderr, "Triton private fence relay: OpenSyncObject producer status=0x%08lx\n", (unsigned long)status);
   if (status == STATUS_INVALID_PARAMETER) {
      open = (D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2) {
         .hNtHandle = shared,
         .hDevice = device.hDevice,
         .Flags.NoGPUAccess = 1,
      };
      status = open_sync(&open);
      if (log)
         fprintf(stderr, "Triton private fence relay: OpenSyncObject packet-only status=0x%08lx\n",
                 (unsigned long)status);
   }
   CloseHandle(shared);
   if (status < 0)
      return HRESULT_FROM_NT(status);
   signaler->fence = open.hSyncObject;
   return S_OK;
}

HRESULT
vgpuFenceSignalerPublish(struct vgpu_fence_signaler *signaler, UINT64 value)
{
   const D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
      .hDevice = signaler->device,
      .ObjectCount = 1,
      .ObjectHandleArray = &signaler->fence,
      .FenceValueArray = &value,
   };
   const NTSTATUS status = signaler->signal_cpu(&signal);
   return status >= 0 ? S_OK : HRESULT_FROM_NT(status);
}

void
vgpuFenceSignalerDestroy(struct vgpu_fence_signaler *signaler)
{
   if (signaler->fence) {
      const D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = signaler->fence };
      const NTSTATUS status = signaler->destroy_sync(&destroy);
      if (status < 0)
         TR_LOG("fence relay: private fence destroy failed status=0x%08lx", (unsigned long)status);
   }
   if (signaler->device) {
      const D3DKMT_DESTROYDEVICE destroy = { .hDevice = signaler->device };
      const NTSTATUS status = signaler->destroy_device(&destroy);
      if (status < 0)
         TR_LOG("fence relay: private device destroy failed status=0x%08lx", (unsigned long)status);
   }
   if (signaler->adapter) {
      const D3DKMT_CLOSEADAPTER close = { .hAdapter = signaler->adapter };
      const NTSTATUS status = signaler->close_adapter(&close);
      if (status < 0)
         TR_LOG("fence relay: private adapter close failed status=0x%08lx", (unsigned long)status);
   }
}

struct vgpu_explicit_fence_relay {
   PTRITON_DEVICE device;
   SRWLOCK lock;
   HANDLE completion_event;
   PTP_WAIT completion_wait;
   HRESULT (WINAPI *set_event)(ID3D11DeviceContext1 *, HANDLE);
   UINT64 (WINAPI *flush)(ID3D11DeviceContext1 *);
   UINT64 (WINAPI *completed)(ID3D11DeviceContext1 *);
   D3DKMT_HANDLE outer;
   struct vgpu_fence_signaler signaler;
   UINT64 submitted;
   UINT64 published;
   HRESULT status;
   BOOL stopping;
   BOOL event_registered;
   BOOL signaler_removed;
};

static void
vgpu_explicit_relay_publish(struct vgpu_explicit_fence_relay *relay, BOOL terminal)
{
   PTRITON_DEVICE pD = relay->device;
   if (relay->signaler_removed || relay->published >= relay->submitted)
      return;

   const HRESULT removed = ID3D11Device1_GetDeviceRemovedReason(pD->pDev1);
   /* Once the inner device is lost, release private waits so teardown can
    * proceed. Keep the failure status for the next DDI on this device. */
   const UINT64 value = terminal || FAILED(removed) ? relay->submitted :
                        min(relay->completed(pD->pCtx1), relay->submitted);
   if (FAILED(removed))
      relay->status = removed;
   if (value <= relay->published)
      return;

   const HRESULT hr = vgpuFenceSignalerPublish(&relay->signaler, value);
   if ((terminal || FAILED(removed)) && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Relay terminal target=%llu removed=0x%08lx signal=0x%08lx", value, removed, hr);
   if (SUCCEEDED(hr)) {
      if (!relay->published && SUCCEEDED(removed))
         fputs("Triton explicit fence: inner completion published from private device\n", stderr);
      relay->published = value;
   } else {
      /* Once WDDM removes the private device its fence handle cannot
       * be signalled again. Keep the failed serial unpublished. */
      relay->signaler_removed = hr == HRESULT_FROM_NT(STATUS_DEVICE_REMOVED);
      if (SUCCEEDED(relay->status))
         relay->status = hr;
      fprintf(stderr, "Triton explicit fence: publish inner completion failed hr=0x%08lx\n", hr);
   }
}

static void
vgpu_explicit_relay_arm(struct vgpu_explicit_fence_relay *relay)
{
   /* Removal need not generate another DXVK completion event. Only arm
    * this backstop while a WDDM wait is outstanding. */
   const LARGE_INTEGER due = { .QuadPart = -250 * 10000LL };
   FILETIME timeout = { due.LowPart, (DWORD)due.HighPart };
   SetThreadpoolWait(relay->completion_wait, relay->completion_event, &timeout);
}

static VOID CALLBACK
vgpu_explicit_relay_complete(PTP_CALLBACK_INSTANCE instance, PVOID data,
                             PTP_WAIT wait, TP_WAIT_RESULT result)
{
   struct vgpu_explicit_fence_relay *relay = data;
   AcquireSRWLockExclusive(&relay->lock);
   if (!relay->stopping && (result == WAIT_OBJECT_0 || result == WAIT_TIMEOUT)) {
      if (result == WAIT_TIMEOUT && vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"Relay recheck submitted=%llu published=%llu", relay->submitted, relay->published);
      vgpu_explicit_relay_publish(relay, FALSE);
      if (!relay->signaler_removed && relay->published < relay->submitted)
         vgpu_explicit_relay_arm(relay);
   }
   ReleaseSRWLockExclusive(&relay->lock);
}

void
vgpuExplicitFencePrepareDestroy(PTRITON_DEVICE pD)
{
   struct vgpu_explicit_fence_relay *relay = pD->explicitOutgoing;
   if (!relay)
      return;

   /* No new submissions after the present drain. Take over the event before
    * destroying hKMContext, which itself may wait for the last serial. */
   AcquireSRWLockExclusive(&relay->lock);
   relay->stopping = TRUE;
   SetThreadpoolWait(relay->completion_wait, NULL, NULL);
   ReleaseSRWLockExclusive(&relay->lock);
   WaitForThreadpoolWaitCallbacks(relay->completion_wait, TRUE);

   const ULONGLONG deadline = GetTickCount64() + TRITON_PRESENT_DRAIN_MS;
   const UINT64 initial = relay->published;
   while (relay->published < relay->submitted) {
      vgpu_explicit_relay_publish(relay, FALSE);
      if (relay->published == relay->submitted)
         break;
      if (FAILED(relay->status) || GetTickCount64() >= deadline ||
          WaitForSingleObject(relay->completion_event, 50) == WAIT_FAILED) {
         /* This private fence has no further users. Release precisely the
          * highest armed wait, never a speculative value during normal use. */
         vgpu_explicit_relay_publish(relay, TRUE);
         break;
      }
   }
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Relay drain initial=%llu submitted=%llu published=%llu status=0x%08lx",
                       initial, relay->submitted, relay->published, relay->status);
}

static void
vgpu_explicit_relay_destroy(struct vgpu_explicit_fence_relay *relay)
{
   if (!relay)
      return;
   PTRITON_DEVICE pD = relay->device;
   if (relay->completion_wait)
      CloseThreadpoolWait(relay->completion_wait);
   if (relay->event_registered)
      relay->set_event(pD->pCtx1, NULL);
   if (relay->completion_event)
      CloseHandle(relay->completion_event);
   vgpuFenceSignalerDestroy(&relay->signaler);
   if (relay->outer) {
      const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = relay->outer };
      pD->KTCallbacks.pfnDestroySynchronizationObjectCb(pD->hRTDevice.handle, &destroy);
   }
   HeapFree(GetProcessHeap(), 0, relay);
}

static HRESULT
vgpu_explicit_relay_init(PTRITON_DEVICE pD)
{
   if (!pD->KTCallbacks.pfnCreateSynchronizationObject2Cb ||
       !pD->KTCallbacks.pfnDestroySynchronizationObjectCb ||
       !pD->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb)
      return E_NOINTERFACE;

   struct vgpu_explicit_fence_relay *relay = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*relay));
   if (!relay)
      return E_OUTOFMEMORY;
   relay->device = pD;
   InitializeSRWLock(&relay->lock);

   HMODULE dxvk = g_dxvk_d3d11;
   if (dxvk) {
      relay->flush = (void *)vgpu_shared_order_export(dxvk, "vgpuDxvkFlushSubmission", "vgpuDxvkFlushSubmission@4");
      relay->completed = (void *)vgpu_shared_order_export(dxvk, "vgpuDxvkCompletedSubmission", "vgpuDxvkCompletedSubmission@4");
      relay->set_event = (void *)vgpu_shared_order_export(dxvk, "vgpuDxvkSetSubmissionEvent", "vgpuDxvkSetSubmissionEvent@8");
   }
   HRESULT hr = relay->flush && relay->completed && relay->set_event ? S_OK : E_NOINTERFACE;
   if (SUCCEEDED(hr)) {
      D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {
         .Info.Type = D3DDDI_MONITORED_FENCE,
         .Info.Flags.Shared = 1,
         .Info.Flags.NtSecuritySharing = 1,
      };
      hr = pD->KTCallbacks.pfnCreateSynchronizationObject2Cb(pD->hRTDevice.handle, &create);
      if (SUCCEEDED(hr))
         relay->outer = create.hSyncObject;
   }
   if (SUCCEEDED(hr)) {
      LUID luid = pD->pAdapter->AdapterLuid;
      if (!luid.HighPart && !luid.LowPart) {
         IDXGIDevice *inner = NULL;
         hr = ID3D11Device1_QueryInterface(pD->pDev1, &IID_IDXGIDevice, (void **)&inner);
         if (SUCCEEDED(hr)) {
            IDXGIAdapter *adapter = NULL;
            hr = IDXGIDevice_GetAdapter(inner, &adapter);
            if (SUCCEEDED(hr)) {
               DXGI_ADAPTER_DESC desc;
               hr = IDXGIAdapter_GetDesc(adapter, &desc);
               if (SUCCEEDED(hr))
                  luid = desc.AdapterLuid;
               IDXGIAdapter_Release(adapter);
            }
            IDXGIDevice_Release(inner);
         }
      }
      if (SUCCEEDED(hr))
         hr = vgpuFenceSignalerInit(&relay->signaler, luid, relay->outer, pD->explicitFenceTrace);
   }
   if (SUCCEEDED(hr)) {
      relay->completion_event = CreateEventW(NULL, FALSE, FALSE, NULL);
      if (!relay->completion_event)
         hr = HRESULT_FROM_WIN32(GetLastError());
   }
   if (SUCCEEDED(hr)) {
      relay->completion_wait = CreateThreadpoolWait(vgpu_explicit_relay_complete, relay, NULL);
      if (!relay->completion_wait)
         hr = HRESULT_FROM_WIN32(GetLastError());
   }
   if (SUCCEEDED(hr)) {
      hr = relay->set_event(pD->pCtx1, relay->completion_event);
      relay->event_registered = SUCCEEDED(hr);
   }
   if (FAILED(hr))
      vgpu_explicit_relay_destroy(relay);
   else
      pD->explicitOutgoing = relay;
   return hr;
}

static void
vgpu_explicit_fence_destroy_input(PTRITON_DEVICE pD, struct triton_fence_input *input)
{
   if (input->inner) {
      ID3D11Fence_Release(input->inner);
      input->inner = NULL;
   }
   if (input->outer) {
      const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = { .hSyncObject = input->outer };
      const HRESULT hr = pD->KTCallbacks.pfnDestroySynchronizationObjectCb(pD->hRTDevice.handle, &destroy);
      if (FAILED(hr))
         TR_LOG("explicit fence: destroy incoming fence failed 0x%08lx", hr);
      input->outer = 0;
   }
}

void
vgpuExplicitFenceDestroy(PTRITON_DEVICE pD)
{
   vgpu_explicit_relay_destroy(pD->explicitOutgoing);
   pD->explicitOutgoing = NULL;
   if (pD->hExplicitWaitContext) {
      D3DDDICB_DESTROYCONTEXT context = { .hContext = pD->hExplicitWaitContext };
      EnterCriticalSection(&pD->kmCtxLock);
      pD->KTCallbacks.pfnDestroyContextCb(pD->hRTDevice.handle, &context);
      LeaveCriticalSection(&pD->kmCtxLock);
      pD->hExplicitWaitContext = NULL;
   }
   vgpu_explicit_fence_destroy_input(pD, &pD->queueInput);
   vgpu_explicit_fence_destroy_input(pD, &pD->sharedInput);
   if (pD->pExplicitContext) {
      ID3D11DeviceContext4_Release(pD->pExplicitContext);
      pD->pExplicitContext = NULL;
   }
}

static HRESULT
vgpu_explicit_fence_import(PTRITON_DEVICE pD, ID3D11Fence *fence, HANDLE shared)
{
   vgpu_interop *interop = NULL;
   HRESULT hr = ID3D11Device1_QueryInterface(pD->pDev1, &vgpu_IID_IDXGIVkInteropDevice1, (void **)&interop);
   if (FAILED(hr))
      return hr;
   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice device;
   VkQueue queue;
   uint32_t family;
   interop->lpVtbl->GetVulkanHandles(interop, &instance, &physical, &device);
   interop->lpVtbl->GetSubmissionQueue(interop, &queue, &family);
   interop->lpVtbl->Release(interop);

   HMODULE icd = pD->Km.VenusModule;
   HMODULE dxvk = g_dxvk_d3d11;
   if (!queue || !icd || !dxvk)
      return E_NOINTERFACE;
   VkSemaphore (WINAPI *get_semaphore)(ID3D11Fence *) =
      (void *)vgpu_shared_order_export(dxvk, "vgpuDxvkFenceSemaphore", "vgpuDxvkFenceSemaphore@4");
   if (!get_semaphore)
      return E_NOINTERFACE;

   const BOOL direct = icd == vgpu_queue_icd(instance, device);
   VkResult result;
   if (direct) {
      VkResult (WINAPI *import_wait)(VkQueue, VkSemaphore, HANDLE) =
         (void *)vgpu_shared_order_export(icd, "vgpuVenusImportQueueWait", "vgpuVenusImportQueueWait@16");
      if (!import_wait)
         return E_NOINTERFACE;
      result = import_wait(queue, get_semaphore(fence), shared);
   } else {
      HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
      PFN_vkGetDeviceProcAddr gdpa = loader ? (void *)GetProcAddress(loader, "vkGetDeviceProcAddr") : NULL;
      PFN_vkImportSemaphoreWin32HandleKHR dispatch =
         gdpa ? (void *)gdpa(device, "vkImportSemaphoreWin32HandleKHR") : NULL;
      VkResult (WINAPI *import_wait)(PFN_vkImportSemaphoreWin32HandleKHR, VkDevice, VkSemaphore, HANDLE) =
         (void *)vgpu_shared_order_export(icd, "vgpuVenusImportLayeredWait", "vgpuVenusImportLayeredWait@20");
      if (!dispatch || !import_wait)
         return E_NOINTERFACE;
      result = import_wait(dispatch, device, get_semaphore(fence), shared);
   }
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Flip11 incoming fence directICD=%d result=%d", direct, result);
   if (result == VK_SUCCESS) {
      fputs("Triton explicit fence: private Venus import initialized\n", stderr);
      return S_OK;
   }
   fprintf(stderr, "Triton explicit fence: private Venus import failed result=%d\n", result);
   return result == VK_ERROR_DEVICE_LOST ? DXGI_ERROR_DEVICE_REMOVED : E_FAIL;
}

static HRESULT
vgpu_explicit_fence_open_incoming(PTRITON_DEVICE pD, struct triton_fence_input *input)
{
   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   PFND3DKMT_SHAREOBJECTS share = gdi ? (void *)GetProcAddress(gdi, "D3DKMTShareObjects") : NULL;
   if (!share || !pD->KTCallbacks.pfnCreateSynchronizationObject2Cb ||
       !pD->KTCallbacks.pfnDestroySynchronizationObjectCb)
      return E_NOINTERFACE;

   ID3D11Device5 *device = NULL;
   HRESULT hr = ID3D11Device1_QueryInterface(pD->pDev1, &IID_ID3D11Device5, (void **)&device);
   if (FAILED(hr))
      return hr;
   if (!pD->pExplicitContext) {
      hr = ID3D11DeviceContext1_QueryInterface(pD->pCtx1, &IID_ID3D11DeviceContext4,
                                             (void **)&pD->pExplicitContext);
      if (FAILED(hr))
         goto done;
   }
   D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {
      .Info.Type = D3DDDI_MONITORED_FENCE,
      .Info.Flags.Shared = 1,
      .Info.Flags.NtSecuritySharing = 1,
      .Info.Flags.NoGPUAccess = 1,
   };
   hr = pD->KTCallbacks.pfnCreateSynchronizationObject2Cb(pD->hRTDevice.handle, &create);
   if (FAILED(hr)) {
      fprintf(stderr, "Triton explicit fence: create WDDM fence failed hr=0x%08lx\n", hr);
      goto done;
   }
   input->outer = create.hSyncObject;
   OBJECT_ATTRIBUTES attributes = { .Length = sizeof(attributes) };
   HANDLE shared = NULL;
   const LONG status = share(1, &input->outer, &attributes, D3DDDI_SYNC_OBJECT_ALL_ACCESS, &shared);
   if (status) {
      fprintf(stderr, "Triton explicit fence: share WDDM fence failed status=0x%08lx\n", status);
      hr = HRESULT_FROM_NT(status);
      goto done;
   }
   ID3D11Fence *fence = NULL;
   hr = ID3D11Device5_CreateFence(device, 0, D3D11_FENCE_FLAG_NONE, &IID_ID3D11Fence, (void **)&fence);
   if (SUCCEEDED(hr)) {
      hr = vgpu_explicit_fence_import(pD, fence, shared);
      if (SUCCEEDED(hr))
         input->inner = fence;
      else
         ID3D11Fence_Release(fence);
   }
   CloseHandle(shared);
done:
   ID3D11Device5_Release(device);
   if (FAILED(hr))
      vgpu_explicit_fence_destroy_input(pD, input);
   return hr;
}

static BOOL
vgpu_explicit_fence_outer_wait(PTRITON_DEVICE pD, HANDLE context, struct triton_fence_input *input)
{
   if (pD->sharedOrderFailed)
      return FALSE;
   if (!context || !pD->KTCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb)
      return vgpu_shared_order_error(pD, "explicit fence context", E_NOINTERFACE);
   if (!input->inner) {
      HRESULT hr = vgpu_explicit_fence_open_incoming(pD, input);
      if (FAILED(hr))
         return vgpu_shared_order_error(pD, "import explicit incoming fence", hr);
   }

   // A private fence carries the outer context's position. The inner Wait
   // must stay asynchronous because the thread may issue the producer signal.
   const UINT64 value = ++input->value;
   const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 signal = {
      .BroadcastContextCount = 1,
      .BroadcastContextArray = &context,
      .ObjectCount = 1,
      .ObjectHandleArray = &input->outer,
      .MonitoredFenceValueArray = &value,
   };
   EnterCriticalSection(&pD->kmCtxLock);
   HRESULT hr = pD->KTCallbacks.pfnSignalSynchronizationObjectFromGpu2Cb(pD->hRTDevice.handle, &signal);
   LeaveCriticalSection(&pD->kmCtxLock);
   if (SUCCEEDED(hr))
      hr = ID3D11DeviceContext4_Wait(pD->pExplicitContext, input->inner, value);
   if (FAILED(hr))
      return vgpu_shared_order_error(pD, "queue explicit incoming fence", hr);
   if (value == 1)
      fputs("Triton explicit fence: outer dependency queued on inner GPU\n", stderr);
   return TRUE;
}

void
vgpuSharedOrderMarkInbound(PTRITON_DEVICE device, PTRITON_RESOURCE resource)
{
   if (!device->sharedOrderResolveHistory || !resource->vgpuSharedOrder)
      return;
   AcquireSRWLockExclusive(&device->sharedHistoryLock);
   if (!resource->vgpuSharedInboundPending) {
      resource->vgpuSharedInboundNext = device->sharedHistoryPending;
      resource->vgpuSharedInboundPending = TRUE;
      device->sharedHistoryPending = resource;
      InterlockedIncrement(&device->sharedHistoryCount);
   }
   ReleaseSRWLockExclusive(&device->sharedHistoryLock);
}

static void
vgpu_shared_history_unlink(PTRITON_DEVICE device, PTRITON_RESOURCE *link)
{
   PTRITON_RESOURCE resource = *link;
   *link = resource->vgpuSharedInboundNext;
   resource->vgpuSharedInboundNext = NULL;
   resource->vgpuSharedInboundPending = FALSE;
   InterlockedDecrement(&device->sharedHistoryCount);
}

void
vgpuSharedOrderForgetInbound(PTRITON_DEVICE device, PTRITON_RESOURCE resource)
{
   if (!device->sharedOrderResolveHistory)
      return;
   AcquireSRWLockExclusive(&device->sharedHistoryLock);
   PTRITON_RESOURCE *link = &device->sharedHistoryPending;
   while (*link && *link != resource)
      link = &(*link)->vgpuSharedInboundNext;
   if (*link)
      vgpu_shared_history_unlink(device, link);
   ReleaseSRWLockExclusive(&device->sharedHistoryLock);
}

BOOL
vgpuSharedOrderFirstAccess(PTRITON_DEVICE device, ID3D11Resource *resource)
{
   if (device->sharedOrderFailed)
      return FALSE;
   if (!resource || !device->sharedHistoryCount)
      return TRUE;
   AcquireSRWLockExclusive(&device->sharedHistoryLock);
   PTRITON_RESOURCE *link = &device->sharedHistoryPending;
   while (*link && (*link)->pResource != resource)
      link = &(*link)->vgpuSharedInboundNext;
   BOOL ok = TRUE;
   if (*link) {
      ok = vgpu_explicit_fence_outer_wait(device, device->hKMContext, &device->sharedInput);
      if (ok) {
         if (device->explicitFenceTrace)
            fprintf(stderr, "Triton shared history: inbound resource=%p\n", *link);
         tritonDwmFenceTraceCount(device, TRITON_DWM_FENCE_HISTORY_INBOUND);
         vgpu_shared_history_unlink(device, link);
      }
   }
   ReleaseSRWLockExclusive(&device->sharedHistoryLock);
   return ok;
}

static HANDLE
vgpu_explicit_fence_wait_context(PTRITON_DEVICE pD)
{
   EnterCriticalSection(&pD->kmCtxLock);
   if (!pD->explicitWaitContextTried) {
      pD->explicitWaitContextTried = TRUE;
      if (pD->KTCallbacks.pfnCreateContextVirtualCb && pD->KTCallbacks.pfnDestroyContextCb) {
         D3DDDICB_CREATECONTEXTVIRTUAL context = { 0 };
         const HRESULT hr = pD->KTCallbacks.pfnCreateContextVirtualCb(pD->hRTDevice.handle, &context);
         if (SUCCEEDED(hr))
            pD->hExplicitWaitContext = context.hContext;
         else
            fprintf(stderr, "Triton explicit fence: separate wait context failed hr=0x%08lx\n", hr);
      }
   }
   HANDLE context = pD->hExplicitWaitContext;
   LeaveCriticalSection(&pD->kmCtxLock);
   return context;
}

void
vgpuExplicitFenceAcquire(PTRITON_DEVICE pD, HANDLE token, BOOL has_resource)
{
   if (pD->sharedOrderFailed)
      return;
   if (!pD->hKMContext || !pD->KTCallbacks.pfnAcquireResourceCb) {
      vgpu_shared_order_error(pD, "acquire token callback", E_NOINTERFACE);
      return;
   }

   HANDLE wait_context = !has_resource && pD->explicitSeparateWait
      ? vgpu_explicit_fence_wait_context(pD) : NULL;
   HANDLE context = wait_context ? wait_context : pD->hKMContext;
   struct triton_fence_input *input = wait_context ? &pD->queueInput : &pD->sharedInput;
   const D3DDDICB_SYNCTOKEN acquire = {
      .hSyncToken = token,
      .BroadcastContextCount = 1,
      .BroadcastContextArray = &context,
   };
   pD->explicitFenceCallback = TRUE;
   const HRESULT hr = pD->KTCallbacks.pfnAcquireResourceCb(pD->hRTDevice.handle, &acquire);
   pD->explicitFenceCallback = FALSE;
   if (FAILED(hr)) {
      vgpu_shared_order_error(pD, "forward acquire token", hr);
      return;
   }

   if (!vgpu_explicit_fence_outer_wait(pD, context, input))
      return;
   if (!pD->explicitFenceTokenLogged) {
      pD->explicitFenceTokenLogged = TRUE;
      fputs("Triton explicit fence: forwarded acquire token\n", stderr);
   }
   if (wait_context && !pD->explicitIsolatedTokenLogged) {
      pD->explicitIsolatedTokenLogged = TRUE;
      fputs("Triton explicit fence: resource-less wait queued on separate context\n", stderr);
   }
   if (has_resource && !pD->explicitResourceTokenLogged) {
      pD->explicitResourceTokenLogged = TRUE;
      fputs("Triton explicit fence: resource acquire queued on original context\n", stderr);
   }
}

void
vgpuExplicitFenceRelease(PTRITON_DEVICE pD, HANDLE token)
{
   if (pD->sharedOrderFailed)
      return;
   if (!pD->hKMContext || !pD->KTCallbacks.pfnReleaseResourceCb) {
      vgpu_shared_order_error(pD, "release token callback", E_NOINTERFACE);
      return;
   }

   /* The runtime's release must follow the WDDM wait for the inner batch. */
   if (!vgpuExplicitFenceFlush(pD))
      return;

   const D3DDDICB_SYNCTOKEN release = {
      .hSyncToken = token,
      .BroadcastContextCount = 1,
      .BroadcastContextArray = &pD->hKMContext,
   };
   const BOOL in_callback = pD->explicitFenceCallback;
   pD->explicitFenceCallback = TRUE;
   const HRESULT hr = pD->KTCallbacks.pfnReleaseResourceCb(pD->hRTDevice.handle, &release);
   pD->explicitFenceCallback = in_callback;
   if (FAILED(hr))
      vgpu_shared_order_error(pD, "forward release token", hr);
   else if (pD->explicitFenceTrace)
      fputs("Triton explicit fence: forwarded release token\n", stderr);
}

BOOL
vgpuExplicitFenceFlush(PTRITON_DEVICE pD)
{
   if (pD->sharedOrderFailed)
      return FALSE;
   if (!pD->hKMContext)
      return vgpu_shared_order_error(pD, "explicit fence relay context", E_NOINTERFACE);
   if (!pD->explicitOutgoing) {
      const HRESULT hr = vgpu_explicit_relay_init(pD);
      if (FAILED(hr))
         return vgpu_shared_order_error(pD, "initialize explicit fence relay", hr);
   }

   // Use the existing in-band completion so an out-of-band marker cannot
   // sit behind a later wait. An unchanged serial is already ordered.
   struct vgpu_explicit_fence_relay *relay = pD->explicitOutgoing;
   AcquireSRWLockShared(&relay->lock);
   HRESULT hr = relay->status;
   const UINT64 submitted = relay->submitted;
   ReleaseSRWLockShared(&relay->lock);
   if (FAILED(hr))
      return vgpu_shared_order_error(pD, "publish explicit inner submission", hr);
   const UINT64 value = relay->flush(pD->pCtx1);
   if (value <= submitted)
      return TRUE;

   const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {
      .hContext = pD->hKMContext,
      .ObjectCount = 1,
      .ObjectHandleArray = &relay->outer,
      .MonitoredFenceValueArray = &value,
   };
   EnterCriticalSection(&pD->kmCtxLock);
   hr = pD->KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb(pD->hRTDevice.handle, &wait);
   LeaveCriticalSection(&pD->kmCtxLock);
   if (FAILED(hr))
      return vgpu_shared_order_error(pD, "queue explicit outer wait", hr);

   AcquireSRWLockExclusive(&relay->lock);
   const UINT64 published = relay->published;
   const BOOL was_idle = relay->submitted == published;
   relay->submitted = value;
   if (FAILED(relay->status))
      vgpu_explicit_relay_publish(relay, FALSE);
   if (was_idle && !relay->signaler_removed && relay->published < relay->submitted) {
      /* Late registration can miss a submission that had already completed. */
      const UINT64 completed = relay->completed(pD->pCtx1);
      if (pD->explicitFenceTrace)
         fprintf(stderr, "Triton explicit fence: relay arm submitted=%llu completed=%llu\n",
                 (unsigned long long)value, (unsigned long long)completed);
      if (completed >= value) {
         SetEvent(relay->completion_event);
         if (pD->explicitFenceTrace)
            fprintf(stderr, "Triton explicit fence: completion already ready submitted=%llu completed=%llu\n",
                    (unsigned long long)value, (unsigned long long)completed);
      }
      vgpu_explicit_relay_arm(relay);
   }
   ReleaseSRWLockExclusive(&relay->lock);
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Relay queued context=%p submitted=%llu published=%llu", pD->hKMContext, value, published);
   if (!pD->explicitFenceFlushLogged) {
      pD->explicitFenceFlushLogged = TRUE;
      fputs("Triton explicit fence: flush relay queued\n", stderr);
   }
   return TRUE;
}

/* IDXGIVkInteropSurface (DXVK dxgi_interfaces.h), C vtable */
static const GUID vgpu_IID_IDXGIVkInteropSurface =
   { 0x5546cf8c, 0x77e7, 0x4341, { 0xb0, 0x5d, 0x8d, 0x4d, 0x50, 0x00, 0xe7, 0x7d } };
typedef struct vgpu_interop_surface vgpu_interop_surface;
struct vgpu_interop_surface_vtbl {
   HRESULT(STDMETHODCALLTYPE *QueryInterface)(vgpu_interop_surface *, REFIID, void **);
   ULONG(STDMETHODCALLTYPE *AddRef)(vgpu_interop_surface *);
   ULONG(STDMETHODCALLTYPE *Release)(vgpu_interop_surface *);
   HRESULT(STDMETHODCALLTYPE *GetDevice)(vgpu_interop_surface *, vgpu_interop **);
   HRESULT(STDMETHODCALLTYPE *GetVulkanImageInfo)(vgpu_interop_surface *, VkImage *,
                                                 VkImageLayout *, VkImageCreateInfo *);
};
struct vgpu_interop_surface {
   const struct vgpu_interop_surface_vtbl *lpVtbl;
};

/* Both scanout and explicit modifier imports require the actual plane
 * stride, including any padding the host added. */
static bool
vgpu_plane_layout(IUnknown *tex, uint64_t *pitch, uint64_t *offset)
{
   vgpu_interop_surface *surf = NULL;
   if (FAILED(tex->lpVtbl->QueryInterface(tex, &vgpu_IID_IDXGIVkInteropSurface, (void **)&surf)))
      return false;
   VkImage img = VK_NULL_HANDLE;
   vgpu_interop *dev = NULL;
   bool ok = false;
   if (SUCCEEDED(surf->lpVtbl->GetVulkanImageInfo(surf, &img, NULL, NULL)) && img &&
       SUCCEEDED(surf->lpVtbl->GetDevice(surf, &dev)) && dev) {
      VkInstance inst;
      VkPhysicalDevice pd;
      VkDevice vkdev;
      ((void(STDMETHODCALLTYPE *)(vgpu_interop *, VkInstance *, VkPhysicalDevice *, VkDevice *))
          dev->lpVtbl->GetVulkanHandles)(dev, &inst, &pd, &vkdev);
      HMODULE vk = GetModuleHandleA("vulkan-1.dll");
      PFN_vkGetInstanceProcAddr gipa =
         vk ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr") : NULL;
      PFN_vkGetDeviceProcAddr gdpa =
         gipa ? (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr") : NULL;
      PFN_vkGetImageSubresourceLayout layout_fn =
         gdpa ? (PFN_vkGetImageSubresourceLayout)gdpa(vkdev, "vkGetImageSubresourceLayout") : NULL;
      if (layout_fn) {
         VkImageSubresource sub = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
         VkSubresourceLayout lay = { 0 };
         layout_fn(vkdev, img, &sub, &lay);
         *pitch = lay.rowPitch;
         *offset = lay.offset;
         ok = lay.rowPitch != 0;
      }
      dev->lpVtbl->Release(dev);
   }
   surf->lpVtbl->Release(surf);
   return ok;
}

/* Runtime callback handles cannot be passed to D3DKMT. Keep a lazily
 * opened helper per Triton device. Temporary aliases must be destroyed
 * through the exact helper that created them, even during replacement. */
struct vgpu_share_device {
   LONG refs;
   D3DKMT_HANDLE adapter, device;
   bool shared_bar_views;
   PFND3DKMT_DESTROYDEVICE destroyDevice;
   PFND3DKMT_CLOSEADAPTER closeAdapter;
   PFND3DKMT_QUERYRESOURCEINFO queryResourceInfo;
   PFND3DKMT_OPENRESOURCE openResource;
   PFND3DKMT_CREATEALLOCATION createAllocation;
   PFND3DKMT_DESTROYALLOCATION destroyAllocation;
   PFND3DKMT_ESCAPE escape;
};

static void
vgpu_share_put(struct vgpu_share_device *kmt)
{
   if (!kmt || InterlockedDecrement(&kmt->refs))
      return;
   D3DKMT_DESTROYDEVICE destroy = { .hDevice = kmt->device };
   D3DKMT_CLOSEADAPTER close = { .hAdapter = kmt->adapter };
   NTSTATUS status = kmt->destroyDevice(&destroy);
   if (!NT_SUCCESS(status))
      TR_LOG("vgpu: destroy share device failed 0x%08lx", status);
   status = kmt->closeAdapter(&close);
   if (!NT_SUCCESS(status))
      TR_LOG("vgpu: close share adapter failed 0x%08lx", status);
   HeapFree(GetProcessHeap(), 0, kmt);
}

static struct vgpu_share_device *
vgpu_share_create(LUID luid)
{
   struct vgpu_share_device api = { .refs = 1 };
   HMODULE gdi = GetModuleHandleA("gdi32.dll");
   if (!gdi)
      gdi = LoadLibraryA("gdi32.dll");
   if (!gdi)
      return NULL;
   PFND3DKMT_ENUMADAPTERS2 enumAdapters2 = (void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
   PFND3DKMT_QUERYADAPTERINFO queryAdapterInfo = (void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
   PFND3DKMT_CREATEDEVICE createDevice = (void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
   api.destroyDevice = (void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
   api.closeAdapter = (void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
   api.queryResourceInfo = (void *)GetProcAddress(gdi, "D3DKMTQueryResourceInfo");
   api.openResource = (void *)GetProcAddress(gdi, "D3DKMTOpenResource");
   api.createAllocation = (void *)GetProcAddress(gdi, "D3DKMTCreateAllocation");
   api.destroyAllocation = (void *)GetProcAddress(gdi, "D3DKMTDestroyAllocation");
   api.escape = (void *)GetProcAddress(gdi, "D3DKMTEscape");
   if (!api.destroyDevice || !api.closeAdapter || !enumAdapters2 || !queryAdapterInfo || !createDevice || !api.queryResourceInfo ||
       !api.openResource || !api.destroyAllocation || !api.escape)
      return NULL;

   D3DKMT_ADAPTERINFO infos[16];
   D3DKMT_ENUMADAPTERS2 e = { .NumAdapters = 16, .pAdapters = infos };
   if (!NT_SUCCESS(enumAdapters2(&e)))
      return NULL;
   struct vgpu_share_device *result = NULL;
   for (ULONG i = 0; i < e.NumAdapters; i++) {
      VIOGPU_ADAPTERINFO ai = { 0 };
      D3DKMT_QUERYADAPTERINFO q = {
         .hAdapter = infos[i].hAdapter,
         .Type = KMTQAITYPE_UMDRIVERPRIVATE,
         .pPrivateDriverData = &ai,
         .PrivateDriverDataSize = sizeof(ai),
      };
      if (!result && ((!luid.LowPart && !luid.HighPart) ||
                      (infos[i].AdapterLuid.LowPart == luid.LowPart && infos[i].AdapterLuid.HighPart == luid.HighPart)) &&
          NT_SUCCESS(queryAdapterInfo(&q)) && ai.IamVioGPU == VIOGPU_IAM) {
         D3DKMT_CREATEDEVICE cd = { .hAdapter = infos[i].hAdapter };
         result = HeapAlloc(GetProcessHeap(), 0, sizeof(*result));
         if (result && NT_SUCCESS(createDevice(&cd))) {
            api.adapter = infos[i].hAdapter;
            api.device = cd.hDevice;
            api.shared_bar_views = ai.Flags.SharedBarViews;
            *result = api;
            continue;
         }
         if (result)
            HeapFree(GetProcessHeap(), 0, result);
         result = NULL;
      }
      D3DKMT_CLOSEADAPTER c = { .hAdapter = infos[i].hAdapter };
      NTSTATUS status = api.closeAdapter(&c);
      if (!NT_SUCCESS(status))
         TR_LOG("vgpu: close enumerated adapter failed 0x%08lx", status);
   }
   return result;
}

static struct vgpu_share_device *
vgpu_share_get(TRITON_KM *km)
{
   AcquireSRWLockShared(&km->ShareLock);
   struct vgpu_share_device *kmt = km->ShareDevice;
   if (kmt)
      InterlockedIncrement(&kmt->refs);
   ReleaseSRWLockShared(&km->ShareLock);
   if (kmt)
      return kmt;

   struct vgpu_share_device *fresh = vgpu_share_create(km->AdapterLuid);
   if (!fresh)
      return NULL;
   AcquireSRWLockExclusive(&km->ShareLock);
   if (!km->ShareDevice)
      km->ShareDevice = fresh;
   kmt = km->ShareDevice;
   InterlockedIncrement(&kmt->refs);
   ReleaseSRWLockExclusive(&km->ShareLock);
   if (fresh != kmt)
      vgpu_share_put(fresh);
   return kmt;
}

static void
vgpu_share_detach(TRITON_KM *km, struct vgpu_share_device *expected)
{
   AcquireSRWLockExclusive(&km->ShareLock);
   struct vgpu_share_device *old = km->ShareDevice;
   if (!expected || old == expected)
      km->ShareDevice = NULL;
   else
      old = NULL;
   ReleaseSRWLockExclusive(&km->ShareLock);
   vgpu_share_put(old);
}

void
vgpuReleaseShareDevice(TRITON_KM *km)
{
   vgpu_share_detach(km, NULL);
}

static bool
vgpu_share_stale(NTSTATUS status)
{
   return status == STATUS_DEVICE_REMOVED || status == STATUS_DEVICE_NOT_CONNECTED ||
          status == STATUS_DEVICE_DOES_NOT_EXIST || status == STATUS_INVALID_HANDLE ||
          status == STATUS_INVALID_PARAMETER || status == STATUS_GRAPHICS_INVALID_DISPLAY_ADAPTER;
}

/* global share handle -> KMD res_id and size, via a transient open */
static NTSTATUS
vgpu_kmt_query(struct vgpu_share_device *kmt, D3DKMT_HANDLE global, uint32_t *res_id, uint64_t *size,
                  uint64_t *cookie, const VIOGPU_BLT_BAR_SOURCE_REQ *bar)
{
   D3DKMT_QUERYRESOURCEINFO q = { .hDevice = kmt->device, .hGlobalShare = global };
   NTSTATUS st = kmt->queryResourceInfo(&q);
   if (!NT_SUCCESS(st) || q.NumAllocations < 1 || q.NumAllocations > 4) {
      TR_LOG("vgpu: D3DKMTQueryResourceInfo(0x%x) failed 0x%lx n=%u", global, st,
             q.NumAllocations);
      return NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st;
   }

   uint8_t drvdata[4][512];
   D3DDDI_OPENALLOCATIONINFO oai[4];
   memset(oai, 0, sizeof(oai));
   for (UINT i = 0; i < q.NumAllocations; i++) {
      oai[i].pPrivateDriverData = drvdata[i];
      oai[i].PrivateDriverDataSize = sizeof(drvdata[i]);
   }
   uint8_t rt[1024], res[1024];
   if (q.PrivateRuntimeDataSize > sizeof(rt) || q.ResourcePrivateDriverDataSize > sizeof(res) ||
       q.TotalPrivateDriverDataSize > sizeof(drvdata)) {
      TR_LOG("vgpu: share handle 0x%x private data too large", global);
      return STATUS_UNSUCCESSFUL;
   }
   D3DKMT_OPENRESOURCE o = {
      .hDevice = kmt->device,
      .hGlobalShare = global,
      .NumAllocations = q.NumAllocations,
      .pOpenAllocationInfo = oai,
      .pPrivateRuntimeData = rt,
      .PrivateRuntimeDataSize = q.PrivateRuntimeDataSize,
      .pResourcePrivateDriverData = res,
      .ResourcePrivateDriverDataSize = q.ResourcePrivateDriverDataSize,
      .pTotalPrivateDriverDataBuffer = drvdata,
      .TotalPrivateDriverDataBufferSize = q.TotalPrivateDriverDataSize,
   };
   st = kmt->openResource(&o);
   if (!NT_SUCCESS(st)) {
      TR_LOG("vgpu: D3DKMTOpenResource(0x%x) failed 0x%lx", global, st);
      return st;
   }

   VIOGPU_ESCAPE esc;
   memset(&esc, 0, sizeof(esc));
   esc.Type = kmt->shared_bar_views ? VIOGPU_RES_QUERY_INFO : VIOGPU_RES_INFO;
   esc.DataLength = sizeof(esc.ResourceInfo);
   esc.ResourceInfo.ResHandle = oai[0].hAllocation;
   /* the creator's (Venus) lookup cookie from the create-time private data:
    * handle-based RES_INFO can resolve to a different allocation */
   if (oai[0].PrivateDriverDataSize >= sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX))
      esc.ResourceInfo.LookupCookie =
         ((const VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX *)oai[0].pPrivateDriverData)->LookupCookie;
   D3DKMT_ESCAPE e = {
      .hAdapter = kmt->adapter,
      .hDevice = kmt->device,
      .pPrivateDriverData = &esc,
      .PrivateDriverDataSize = sizeof(esc),
   };
   st = kmt->escape(&e);
   bool ok = NT_SUCCESS(st) && esc.ResourceInfo.IsCreated && esc.ResourceInfo.Id;
   if (ok) {
      *res_id = esc.ResourceInfo.Id;
      *size = esc.ResourceInfo.Size;
      *cookie = esc.ResourceInfo.LookupCookie;
   } else {
      TR_LOG("vgpu: RES_INFO for share 0x%x failed 0x%lx created=%d id=%u", global, st,
             esc.ResourceInfo.IsCreated, esc.ResourceInfo.Id);
   }

   if (ok && bar) {
      esc.Type = VIOGPU_RES_ACQUIRE_VIEW;
      st = kmt->escape(&e);
      ok = false;
      if (NT_SUCCESS(st)) {
         esc.Type = VIOGPU_BLT_BAR_SOURCE;
         esc.DataLength = sizeof(esc.BltBarSource);
         esc.BltBarSource = *bar;
         esc.BltBarSource.Allocation = oai[0].hAllocation;
         esc.BltBarSource.LookupCookie = *cookie;
         st = kmt->escape(&e);
         ok = NT_SUCCESS(st);

         esc.Type = VIOGPU_RES_RELEASE_VIEW;
         esc.DataLength = sizeof(esc.ResRelease);
         esc.ResRelease = (VIOGPU_RES_RELEASE_REQ){
            .ResHandle = oai[0].hAllocation, .LookupCookie = *cookie,
         };
         NTSTATUS released = kmt->escape(&e);
         if (!NT_SUCCESS(released)) {
            st = released;
            ok = false;
         }
      }
      if (!ok)
         TR_LOG("vgpu: BAR export registration failed (status=0x%08lx)", (unsigned long)st);
   }

   D3DKMT_DESTROYALLOCATION d = { .hDevice = kmt->device, .hResource = o.hResource };
   NTSTATUS closed = kmt->destroyAllocation(&d);
   if (!NT_SUCCESS(closed)) {
      TR_LOG("vgpu: release transient share failed 0x%08lx", closed);
      if (vgpu_share_stale(closed))
         return closed;
   }
   return ok ? STATUS_SUCCESS : (NT_SUCCESS(st) ? STATUS_UNSUCCESSFUL : st);
}

static bool
vgpu_kmt_res_info(TRITON_KM *km, D3DKMT_HANDLE global, uint32_t *res_id, uint64_t *size,
                  uint64_t *cookie, const VIOGPU_BLT_BAR_SOURCE_REQ *bar)
{
   for (unsigned attempt = 0; attempt < 2; ++attempt) {
      struct vgpu_share_device *kmt = vgpu_share_get(km);
      if (!kmt)
         return false;
      NTSTATUS status = vgpu_kmt_query(kmt, global, res_id, size, cookie, bar);
      if (vgpu_share_stale(status))
         vgpu_share_detach(km, kmt);
      vgpu_share_put(kmt);
      if (!vgpu_share_stale(status))
         return NT_SUCCESS(status);
   }
   return false;
}

extern ULONGLONG vgpuMintAllocCookie(void);

BOOL
vgpuPrepareBarBltAlias(TRITON_KM *km, HANDLE share, UINT width, UINT height, UINT pitch, UINT offset,
                       VIOGPU_CREATE_ALLOCATION_ALIAS *alias)
{
   const VIOGPU_BLT_BAR_SOURCE_REQ layout = {.Width = width, .Height = height, .Pitch = pitch, .Offset = offset};
   uint32_t id;
   uint64_t size, cookie;
   if (!share || !vgpu_kmt_res_info(km, (D3DKMT_HANDLE)(uintptr_t)share, &id, &size, &cookie, &layout))
      return FALSE;

   *alias = (VIOGPU_CREATE_ALLOCATION_ALIAS) {
      .Base.Base.Type = VIOGPU_RESOURCE_TYPE_SHARED,
      .Base.Base.Size = size,
      .Base.Base.OptionsShared.blob_id = id,
      .Base.Base.OptionsShared.create_ctx_id = VIOGPU_SHARED_IMPORT_CTX,
      .Base.Base.OptionsShared.width = width,
      .Base.Base.OptionsShared.height = height,
      .Base.Base.OptionsShared.format = DXGI_FORMAT_B8G8R8A8_UNORM,
      .Base.Base.OptionsShared.sample_count = 1,
      .Base.Base.OptionsShared.mip_levels = 1,
      .Base.Base.OptionsShared.array_size = 1,
      .Base.LookupCookie = vgpuMintAllocCookie(),
      .SourceCookie = cookie,
   };
   return TRUE;
}

void
vgpuResizeBarBltAlias(VIOGPU_CREATE_ALLOCATION_ALIAS *alias, UINT width, UINT height)
{
   alias->Base.Base.OptionsShared.width = width;
   alias->Base.Base.OptionsShared.height = height;
   alias->Base.LookupCookie = vgpuMintAllocCookie();
}

typedef HANDLE(WINAPI *PFN_VKD3D_RESOURCE_KMT_VGPU)(IUnknown *);

/* KMT handle of a vkd3d-proton shared resource (exported by our vkd3d build);
 * NULL for anything else.  The resource must be an ID3D12Resource: only call
 * it on objects that are not DXVK textures. */
static HANDLE
vgpu_vkd3d_resource_kmt(IUnknown *res)
{
   static const GUID iid_d3d12_resource = { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };
   HMODULE core = vgpuVkd3dModule();
   PFN_VKD3D_RESOURCE_KMT_VGPU fn =
      core ? (PFN_VKD3D_RESOURCE_KMT_VGPU)(void *)GetProcAddress(core, "vkd3d_vgpu_resource_kmt") : NULL;
   IUnknown *d3d12 = NULL;
   if (!fn || FAILED(res->lpVtbl->QueryInterface(res, &iid_d3d12_resource, (void **)&d3d12)))
      return NULL;
   HANDLE h = fn(d3d12);
   d3d12->lpVtbl->Release(d3d12);
   return h;
}

bool
tritonSharedBridgeExportBlob(TRITON_KM *km, void *pResourceWrapper, struct triton_shared_texture_desc *desc)
{
   IUnknown *tex = pResourceWrapper;
   IDXGIResource *dxgi = NULL;
   HANDLE share = NULL;
   HRESULT hr = E_NOINTERFACE;
   bool d3d12 = false;
   if (SUCCEEDED(tex->lpVtbl->QueryInterface(tex, &vgpu_IID_IDXGIResource, (void **)&dxgi))) {
      hr = IDXGIResource_GetSharedHandle(dxgi, &share);
      IDXGIResource_Release(dxgi);
   } else {
      /* a vkd3d-proton ID3D12Resource on a shared heap: our vkd3d build
       * exports its memory's KMT handle */
      share = vgpu_vkd3d_resource_kmt(tex);
      hr = share ? S_OK : E_FAIL;
      d3d12 = true;
   }
   if (FAILED(hr) || !share || share == INVALID_HANDLE_VALUE) {
      TR_LOG("vgpu: export: no shared handle (hr=0x%08lx%s)", hr, d3d12 ? ", D3D12" : "");
      return false;
   }

   uint32_t res_id = 0;
   uint64_t size = 0;
   if (!vgpu_kmt_res_info(km, (D3DKMT_HANDLE)(uintptr_t)share, &res_id, &size, &desc->backing_cookie, NULL))
      return false;

   desc->blob_id = res_id;
   desc->create_ctx_id = VIOGPU_SHARED_IMPORT_CTX;
   desc->modifier = (uint64_t)(uintptr_t)share;
   desc->allocation_size = size;
   desc->plane_count = 1;
   desc->texture_layout = 0;
   uint64_t pitch = 0, offset = 0;
   if (d3d12) {
      HMODULE core = vgpuVkd3dModule();
      BOOL (WINAPI *get_layout)(IUnknown *, VkSubresourceLayout *) =
         core ? (void *)GetProcAddress(core, "vkd3d_vgpu_linear_texture_layout") : NULL;
      VkSubresourceLayout layout;
      if (get_layout && get_layout(tex, &layout)) {
         pitch = layout.rowPitch;
         offset = layout.offset;
      }
   } else {
      vgpu_plane_layout(tex, &pitch, &offset);
   }
   if (pitch)
      desc->texture_layout = TRITON_TEXTURE_LAYOUT_DRM_LINEAR;
   desc->planes[0].offset = offset;
   desc->planes[0].pitch = pitch;
   TR_LOG("vgpu: export res_id=%u share=0x%x size=%llu pitch=%llu", res_id,
          (unsigned)(uintptr_t)share, (unsigned long long)size, (unsigned long long)pitch);
   return true;
}

bool
tritonSharedBridgeImportRes(void *pDeviceWrapper, uint32_t res_id, uint64_t size,
                            uint32_t *out_alloc, uint32_t *out_res_kmt)
{
   /* Venus attaches the memory to its own context when it imports the share
    * handle (CreateTexture2DFromSharedHandle); nothing to hold here. */
   (void)pDeviceWrapper;
   (void)res_id;
   (void)size;
   *out_alloc = 0;
   *out_res_kmt = 0;
   return true;
}

void
tritonSharedBridgeReleaseImportRes(void *pDeviceWrapper, uint32_t alloc, uint32_t res_kmt)
{
   (void)pDeviceWrapper;
   (void)alloc;
   (void)res_kmt;
}


static NTSTATUS
vgpu_create_import_alias(struct vgpu_share_device *kmt, uint32_t res_id, const struct triton_shared_texture_desc *desc,
                         D3DKMT_HANDLE *resource, D3DKMT_HANDLE *share)
{
   if (!kmt->createAllocation)
      return STATUS_NOT_SUPPORTED;

   VIOGPU_CREATE_RESOURCE_EXCHANGE resourceData = { 0 };
   VIOGPU_CREATE_ALLOCATION_ALIAS alias = {
      .Base = {
         .Base = {
            .Type = VIOGPU_RESOURCE_TYPE_IMPORT,
            .OptionsImport = { .res_id = res_id },
            .Size = desc->allocation_size,
         },
         .LookupCookie = vgpuMintAllocCookie(),
      },
      .SourceCookie = desc->backing_cookie,
   };
   D3DDDI_ALLOCATIONINFO info = {
      .pPrivateDriverData = &alias,
      .PrivateDriverDataSize = sizeof(alias),
   };
   D3DKMT_CREATEALLOCATION create = {
      .hDevice = kmt->device,
      .pPrivateDriverData = &resourceData,
      .PrivateDriverDataSize = sizeof(resourceData),
      .NumAllocations = 1,
      .pAllocationInfo = &info,
      .Flags = { .CreateResource = 1, .CreateShared = 1 },
   };
   NTSTATUS status = kmt->createAllocation(&create);
   if (NT_SUCCESS(status)) {
      *resource = create.hResource;
      *share = create.hGlobalShare;
   }
   return status;
}

static NTSTATUS
vgpu_open_alias(TRITON_KM *km, uint32_t res_id, const struct triton_shared_texture_desc *desc,
                D3DKMT_HANDLE *resource, D3DKMT_HANDLE *share, struct vgpu_share_device **owner)
{
   NTSTATUS status = STATUS_DEVICE_REMOVED;
   for (unsigned attempt = 0; attempt < 2; ++attempt) {
      struct vgpu_share_device *kmt = vgpu_share_get(km);
      if (!kmt)
         return STATUS_DEVICE_REMOVED;
      if (desc->modifier) {
         /* A failed DXVK import can have a valid share. Refresh the
          * helper before treating an invalid global handle as expired. */
         D3DKMT_QUERYRESOURCEINFO query = {
            .hDevice = kmt->device,
            .hGlobalShare = (D3DKMT_HANDLE)desc->modifier,
         };
         status = kmt->queryResourceInfo(&query);
         if (!attempt && vgpu_share_stale(status)) {
            vgpu_share_detach(km, kmt);
            vgpu_share_put(kmt);
            continue;
         }
         if (status != STATUS_INVALID_HANDLE && status != STATUS_INVALID_PARAMETER) {
            if (vgpu_share_stale(status))
               vgpu_share_detach(km, kmt);
            vgpu_share_put(kmt);
            return NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
         }
      }
      status = vgpu_create_import_alias(kmt, res_id, desc, resource, share);
      if (NT_SUCCESS(status)) {
         *owner = kmt;
         return status;
      }
      if (vgpu_share_stale(status))
         vgpu_share_detach(km, kmt);
      vgpu_share_put(kmt);
      if (!vgpu_share_stale(status))
         break;
   }
   return status;
}

HRESULT
vgpuOpenSharedTexture12(TRITON_KM *km, ID3D12Device *device, const D3D12_RESOURCE_DESC *texture,
                        const VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS *options,
                        UINT res_id, UINT64 size, ID3D12Resource **out)
{
   HMODULE core = vgpuVkd3dModule();
   HRESULT (WINAPI *import)(ID3D12Device *, const D3D12_RESOURCE_DESC *, HANDLE,
                            const VkSubresourceLayout *, const UINT64 *, ID3D12Resource **) =
      core ? (void *)GetProcAddress(core, "vkd3d_vgpu_open_linear_texture") : NULL;
   if (!import)
      return E_NOINTERFACE;

   struct vgpu_share_device *kmt = NULL;
   struct triton_shared_texture_desc desc = {
      .allocation_size = size,
      .backing_cookie = VioGpuSharedTexCookie(options->create_ctx_id, options->blob_id),
   };
   D3DKMT_HANDLE resource = 0, share = 0;
   NTSTATUS status = vgpu_open_alias(km, res_id, &desc, &resource, &share, &kmt);
   if (!NT_SUCCESS(status))
      return HRESULT_FROM_NT(status);

   HRESULT hr = E_FAIL;
   if (resource && share) {
      const VkSubresourceLayout plane = {
         .offset = options->planes[0].offset,
         .rowPitch = options->planes[0].pitch,
      };
      const BOOL tiled = options->texture_layout == TRITON_TEXTURE_LAYOUT_NV14_COMPANION ||
                         options->texture_layout == TRITON_TEXTURE_LAYOUT_NV14;
      vgpu_flip_layout_fn entry = tiled ? vgpu_flip_entry(km->VenusModule) : NULL;
      if (!tiled || entry) {
         if (entry)
            entry(options->width, options->height, plane.rowPitch, plane.offset);
         hr = import(device, texture, (HANDLE)(uintptr_t)share, &plane, &size, out);
         if (entry && !entry(0, 0, 0, 0) && SUCCEEDED(hr)) {
            if (*out)
               ID3D12Resource_Release(*out);
            *out = NULL;
            hr = E_FAIL;
         }
      }
   }
   if (resource) {
      const D3DKMT_DESTROYALLOCATION destroy = { .hDevice = kmt->device, .hResource = resource };
      status = kmt->destroyAllocation(&destroy);
      if (!NT_SUCCESS(status))
         TR_LOG("12.shared: close temporary KMT alias failed status=0x%08lx", status);
   }
   vgpu_share_put(kmt);
   return hr;
}

static HRESULT
vgpu_open_dxvk_texture(HMODULE icd, vgpu_interop *interop, const D3D11_TEXTURE2D_DESC1 *texture_desc,
                       const struct triton_shared_texture_desc *desc, HANDLE handle,
                       ID3D11Texture2D **texture)
{
   if (desc->texture_layout != TRITON_TEXTURE_LAYOUT_NV14 &&
       desc->texture_layout != TRITON_TEXTURE_LAYOUT_NV14_COMPANION)
      return interop->lpVtbl->CreateTexture2DFromSharedHandle(interop, texture_desc, handle, texture);

   const BOOL typeless = desc->format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                         desc->format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                         desc->format == DXGI_FORMAT_B8G8R8X8_TYPELESS;
   vgpu_flip_layout_fn entry = typeless ? vgpu_typeless_entry(icd) : vgpu_flip_entry(icd);
   if (!entry || desc->plane_count != 1 || !desc->planes[0].pitch ||
       !desc->width || !desc->height)
      return E_INVALIDARG;

   entry(desc->width, desc->height, desc->planes[0].pitch, desc->planes[0].offset);
   HRESULT hr = interop->lpVtbl->CreateTexture2DFromSharedHandle(interop, texture_desc, handle, texture);
   BOOL used = entry(0, 0, 0, 0);
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Flip11 import nv14=%d %ux%u pitch=%llu hr=0x%08lx",
                       used, desc->width, desc->height, desc->planes[0].pitch, hr);
   if (!used && SUCCEEDED(hr)) {
      if (*texture)
         ID3D11Texture2D_Release(*texture);
      *texture = NULL;
      return E_FAIL;
   }
   return hr;
}

static HRESULT
vgpu_recover_expired_share(TRITON_KM *km, vgpu_interop *interop, const D3D11_TEXTURE2D_DESC1 *texture_desc,
                           uint32_t res_id, const struct triton_shared_texture_desc *desc,
                           HRESULT original_hr, ID3D11Texture2D **texture)
{
   struct vgpu_share_device *kmt = NULL;
   D3DKMT_HANDLE resource = 0, share = 0;
   NTSTATUS status = vgpu_open_alias(km, res_id, desc, &resource, &share, &kmt);
   if (!NT_SUCCESS(status))
      return original_hr;
   HRESULT hr = original_hr;
   if (resource && share) {
      hr = vgpu_open_dxvk_texture(km->VenusModule, interop, texture_desc, desc, (HANDLE)(uintptr_t)share, texture);
   } else {
      TR_LOG("vgpu: expired share alias for res_id=%u failed 0x%08lx", res_id, (unsigned long)status);
   }

   if (resource) {
      D3DKMT_DESTROYALLOCATION destroy = { .hDevice = kmt->device, .hResource = resource };
      status = kmt->destroyAllocation(&destroy);
      if (!NT_SUCCESS(status))
         TR_LOG("vgpu: close share alias for res_id=%u failed 0x%08lx", res_id, (unsigned long)status);
   }
   vgpu_share_put(kmt);
   return hr;
}

void *
tritonSharedBridgeOpenRes(TRITON_KM *km, void *pDeviceWrapper, uint32_t res_id,
                          const struct triton_shared_texture_desc *desc)
{
   IUnknown *dev = pDeviceWrapper;
   if (desc->create_ctx_id != VIOGPU_SHARED_IMPORT_CTX || !desc->modifier) {
      TR_LOG("vgpu: open res_id=%u: not a vgpu export (ctx=0x%x)", res_id, desc->create_ctx_id);
      return NULL;
   }

   vgpu_interop *interop = NULL;
   if (FAILED(dev->lpVtbl->QueryInterface(dev, &vgpu_IID_IDXGIVkInteropDevice1,
                                          (void **)&interop))) {
      TR_LOG("vgpu: open: no DXVK interop interface");
      return NULL;
   }

   D3D11_TEXTURE2D_DESC1 d;
   memset(&d, 0, sizeof(d));
   d.Width = desc->width;
   d.Height = desc->height;
   d.MipLevels = desc->mip_levels ? desc->mip_levels : 1;
   d.ArraySize = desc->array_size ? desc->array_size : 1;
   d.Format = (DXGI_FORMAT)desc->format;
   d.SampleDesc.Count = desc->sample_count ? desc->sample_count : 1;
   d.Usage = (D3D11_USAGE)desc->usage;
   d.BindFlags = desc->bind_flags;
   d.CPUAccessFlags = desc->cpu_access_flags;
   d.MiscFlags = desc->misc_flags;
   d.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;

   ID3D11Texture2D *tex = NULL;
   HRESULT hr = vgpu_open_dxvk_texture(km->VenusModule, interop, &d, desc, (HANDLE)(uintptr_t)desc->modifier, &tex);
   if (FAILED(hr) && !tex && desc->backing_cookie)
      hr = vgpu_recover_expired_share(km, interop, &d, res_id, desc, hr, &tex);
   interop->lpVtbl->Release(interop);
   if (FAILED(hr) || !tex) {
      TR_LOG("vgpu: open res_id=%u share=0x%llx %ux%u fmt=%u failed 0x%08lx", res_id,
             (unsigned long long)desc->modifier, desc->width, desc->height, desc->format, hr);
      return NULL;
   }
   return tex;
}

/* ---- framebuffer present ------------------------------------------------- */

/* Frames of the display primaries reach the host display through the KMD's
 * 2D framebuffer resource (VIOGPU_FB_PRESENT): read back the finished frame
 * into a CPU staging texture and let the KMD copy it.  dma-buf scanout of the
 * GPU primary itself reaches QEMU but not the egl-headless display on an
 * NVIDIA host.  Called under tritonPresentLock.
 *
 * Asynchronous by default: the present only queues the GPU copy into one of
 * VGPU_FB_RING persistently mapped readback textures and signals a private
 * fence; a worker thread waits for the fence and does the escape, so the
 * presenting thread (DWM) does not wait for the GPU or the CPU copy.  Frames
 * reach the KMD in present order. */
#define VGPU_FB_RING 3
struct vgpu_fb_job {
   UINT64 value; /* fence value signalled after the copy */
   LONG x0, y0, x1, y1;
   UINT slot;
   LARGE_INTEGER queued;
};
static struct {
   PTRITON_DEVICE dev;
   ID3D11Texture2D *staging; /* synchronous path */
   UINT width, height;
   DXGI_FORMAT format;
   bool need_full; /* staging recreated or the KMD asked for a full frame */
   /* asynchronous path */
   bool async, async_failed;
   ID3D11Texture2D *ring[VGPU_FB_RING];
   uint8_t *ptr[VGPU_FB_RING];
   UINT pitch[VGPU_FB_RING];
   bool busy[VGPU_FB_RING];
   UINT dropped; /* queued frames replaced by a newer one */
   ID3D11Fence *fence;
   UINT64 fence_value;
   HANDLE thread;
   CRITICAL_SECTION lock;
   bool lock_init;
   CONDITION_VARIABLE cv_job, cv_done;
   struct vgpu_fb_job jobs[VGPU_FB_RING];
   UINT head, count;
   bool stop;
   TRITON_KM km;
   volatile LONG worker_need_full;
} vgpu_fb;

enum vgpu_scanout_mode {
   VGPU_SCANOUT_UNSET = -1,
   VGPU_SCANOUT_FRAMEBUFFER,
   VGPU_SCANOUT_BLOB,
   VGPU_SCANOUT_BLOB_DIRECT,
};

static enum vgpu_scanout_mode
vgpu_get_scanout_mode(void)
{
   static enum vgpu_scanout_mode mode = VGPU_SCANOUT_UNSET;
   if (mode == VGPU_SCANOUT_UNSET) {
      char v[16] = "";
      DWORD n = sizeof(v);
      enum vgpu_scanout_mode selected = VGPU_SCANOUT_FRAMEBUFFER;
      const char *label = "framebuffer copy";
      if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\vgpu", "Scanout",
                       RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, NULL, v, &n) == ERROR_SUCCESS) {
         if (!_stricmp(v, "blob")) {
            selected = VGPU_SCANOUT_BLOB;
            label = "blob (GPU copy)";
         } else if (!_stricmp(v, "blob-direct")) {
            selected = VGPU_SCANOUT_BLOB_DIRECT;
            label = "blob (direct render)";
         }
      }
      mode = selected;
      TR_LOG("vgpu: scanout mode %s", label);
   }
   return mode;
}

static bool
vgpu_blob_scanout(void)
{
   return vgpu_get_scanout_mode() != VGPU_SCANOUT_FRAMEBUFFER;
}

/* For tritonResource.c / tritonDxgi.c: whether scanout primaries must hold the frame themselves. */
BOOL
vgpuBlobScanout(void)
{
   return vgpu_blob_scanout();
}

BOOL
vgpuDirectBlobScanout(void)
{
   return vgpu_get_scanout_mode() == VGPU_SCANOUT_BLOB_DIRECT;
}

static UINT vgpu_stats_every(void);

/* Every vgpu_stats_every() presents: average share of the frame that was updated and the time
 * spent waiting for the readback (Map) and in the KMD escape. */
static void
vgpu_fb_stats(UINT64 area, UINT64 full, const LARGE_INTEGER t[3])
{
   static LARGE_INTEGER freq;
   static double map_us, esc_us;
   static UINT64 sum_area, sum_full;
   static UINT n;
   if (!freq.QuadPart)
      QueryPerformanceFrequency(&freq);
   const double us = 1e6 / (double)freq.QuadPart;
   map_us += (double)(t[1].QuadPart - t[0].QuadPart) * us;
   esc_us += (double)(t[2].QuadPart - t[1].QuadPart) * us;
   sum_area += area;
   sum_full += full;
   if (++n == vgpu_stats_every()) {
      TR_LOG("vgpu: fb stats n=%u updated=%u%% avg us: copy+map=%u escape=%u", n,
             (UINT)(sum_area * 100 / (sum_full ? sum_full : 1)), (UINT)(map_us / n), (UINT)(esc_us / n));
      map_us = esc_us = 0;
      sum_area = sum_full = 0;
      n = 0;
   }
}

/* HKLM\SOFTWARE\vgpu FbAsync (REG_DWORD) = 0 turns the asynchronous framebuffer
 * present off.  Read once per process. */
static bool
vgpu_fb_async_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0) {
      DWORD v = 1, n = sizeof(v);
      if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\vgpu", "FbAsync", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
                       NULL, &v, &n) != ERROR_SUCCESS)
         v = 1;
      enabled = v != 0;
   }
   return enabled;
}

/* Worker-side statistics, logged every vgpu_stats_every() frames: queue-to-ready
 * (GPU copy latency) and the escape. */
static void
vgpu_fb_async_stats(UINT64 area, UINT64 full, const LARGE_INTEGER *queued, const LARGE_INTEGER *ready,
                    const LARGE_INTEGER *done)
{
   static LARGE_INTEGER freq;
   static double wait_us, esc_us;
   static UINT64 sum_area, sum_full;
   static UINT n;
   if (!freq.QuadPart)
      QueryPerformanceFrequency(&freq);
   const double us = 1e6 / (double)freq.QuadPart;
   wait_us += (double)(ready->QuadPart - queued->QuadPart) * us;
   esc_us += (double)(done->QuadPart - ready->QuadPart) * us;
   sum_area += area;
   sum_full += full;
   if (++n == vgpu_stats_every()) {
      TR_LOG("vgpu: fb async stats n=%u updated=%u%% avg us: gpu=%u escape=%u, dropped %u", n,
             (UINT)(sum_area * 100 / (sum_full ? sum_full : 1)), (UINT)(wait_us / n), (UINT)(esc_us / n),
             vgpu_fb.dropped);
      vgpu_fb.dropped = 0;
      wait_us = esc_us = 0;
      sum_area = sum_full = 0;
      n = 0;
   }
}

/* HKLM\SOFTWARE\vgpu TearCheck (REG_DWORD) = 1: classify every frame handed to the KMD
 * (the exact pixels that go to the host) for the src/umd/tearcheck test programs, which alternate
 * solid red and blue frames: a frame showing both colours mixed two app frames.  Counts are logged
 * every 300 frames with the presenting process.  Read once per process; off by default. */
static DWORD
vgpu_reg_dword(const char *name, DWORD def)
{
   DWORD v = def, n = sizeof(v);
   if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\vgpu", name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, NULL, &v,
                    &n) != ERROR_SUCCESS)
      v = def;
   return v;
}

static bool
vgpu_tearcheck_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = vgpu_reg_dword("TearCheck", 0) != 0;
   return enabled;
}

/* TearCheckDump (REG_DWORD, polled every 60 frames): when it changes to a new non-zero N, the next
 * N handed-over frames are written as C:\\vgpu\\hand\\<process>-<frame>.bmp, for inspecting exactly
 * what went to the host.  Set it while the scene of interest runs. */
static void
vgpu_tearcheck_dump(const uint8_t *px, UINT pitch, LONG w, LONG h, DXGI_FORMAT fmt, LONG frame)
{
   static DWORD seen, left;
   if (frame % 60 == 0) {
      const DWORD v = vgpu_reg_dword("TearCheckDump", 0);
      if (v && v != seen) {
         left = v;
         CreateDirectoryA("C:\\vgpu\\hand", NULL);
      }
      seen = v;
   }
   if (!left)
      return;
   left--;
   char exe[MAX_PATH] = "?", name[MAX_PATH];
   GetModuleFileNameA(NULL, exe, sizeof(exe));
   const char *base = strrchr(exe, '\\');
   snprintf(name, sizeof(name), "C:\\vgpu\\hand\\%s-%05ld.bmp", base ? base + 1 : exe, frame);
   HANDLE f = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
   if (f == INVALID_HANDLE_VALUE)
      return;
   BITMAPFILEHEADER fh = { 0x4d42, 0, 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) };
   BITMAPINFOHEADER ih = { sizeof(ih), w, -h, 1, 32, BI_RGB };
   fh.bfSize = fh.bfOffBits + (DWORD)(w * h * 4);
   DWORD wr;
   WriteFile(f, &fh, sizeof(fh), &wr, NULL);
   WriteFile(f, &ih, sizeof(ih), &wr, NULL);
   const bool bgra = fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
                     fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
   uint8_t *row = (uint8_t *)malloc((size_t)w * 4);
   for (LONG y = 0; y < h && row; y++) {
      const uint8_t *src = px + (SIZE_T)y * pitch;
      memcpy(row, src, (size_t)w * 4);
      if (!bgra)
         for (LONG x = 0; x < w; x++) {
            uint8_t t = row[x * 4];
            row[x * 4] = row[x * 4 + 2];
            row[x * 4 + 2] = t;
         }
      WriteFile(f, row, (DWORD)(w * 4), &wr, NULL);
   }
   free(row);
   CloseHandle(f);
}

static void
vgpu_tearcheck(const uint8_t *px, UINT pitch, LONG w, LONG h, DXGI_FORMAT fmt)
{
   static LONG frames, red_frames, blue_frames, mixed, other;
   const bool bgra = fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
                     fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
   UINT red = 0, blue = 0, n = 0;
   for (LONG y = h / 64; y < h; y += max(h / 32, 1L))
      for (LONG x = w / 128; x < w; x += max(w / 64, 1L)) {
         const uint8_t *p = px + (SIZE_T)y * pitch + (SIZE_T)x * 4;
         const uint8_t r = bgra ? p[2] : p[0], g = p[1], b = bgra ? p[0] : p[2];
         if (r > 180 && g < 80 && b < 80)
            red++;
         else if (b > 180 && g < 80 && r < 80)
            blue++;
         n++;
      }
   frames++;
   vgpu_tearcheck_dump(px, pitch, w, h, fmt, frames);
   if (red > n / 50 && blue > n / 50)
      mixed++;
   else if (red > n / 50)
      red_frames++;
   else if (blue > n / 50)
      blue_frames++;
   else
      other++;
   if (frames % 300 == 0) {
      char exe[MAX_PATH] = "?";
      GetModuleFileNameA(NULL, exe, sizeof(exe));
      const char *base = strrchr(exe, '\\');
      TR_LOG("vgpu: tearcheck %s frames=%ld red=%ld blue=%ld MIXED=%ld other=%ld (box %ldx%ld)", base ? base + 1 : exe,
             frames, red_frames, blue_frames, mixed, other, w, h);
   }
}

static DWORD WINAPI
vgpu_fb_worker(void *arg)
{
   (void)arg;
   HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
   EnterCriticalSection(&vgpu_fb.lock);
   for (;;) {
      while (!vgpu_fb.count && !vgpu_fb.stop)
         SleepConditionVariableCS(&vgpu_fb.cv_job, &vgpu_fb.lock, INFINITE);
      if (!vgpu_fb.count)
         break; /* stopping, queue drained */
      const struct vgpu_fb_job job = vgpu_fb.jobs[vgpu_fb.head];
      LeaveCriticalSection(&vgpu_fb.lock);

      /* wait for the readback: yield first, then sleep in 200 us steps; give up
       * after 2 s without reading an unfinished or removed mapping */
      const ULONGLONG deadline = GetTickCount64() + 2000;
      UINT64 completed;
      for (UINT spins = 0; (completed = ID3D11Fence_GetCompletedValue(vgpu_fb.fence)) < job.value; spins++) {
         if (GetTickCount64() > deadline) {
            static LONG n;
            if (InterlockedIncrement(&n) <= 3)
               TR_LOG("vgpu: fb async: fence %llu not reached after 2 s", (unsigned long long)job.value);
            break;
         }
         if (spins < 32 || !timer) {
            SwitchToThread();
         } else {
            LARGE_INTEGER due = { .QuadPart = -2000 }; /* 200 us */
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
               WaitForSingleObject(timer, INFINITE);
         }
      }
      if (completed == UINT64_MAX || completed < job.value) {
         InterlockedExchange(&vgpu_fb.worker_need_full, 1);
         goto finish_job;
      }
      LARGE_INTEGER ready, done;
      QueryPerformanceCounter(&ready);
      {
         /* the first frames' centre pixel tells a black-screen report apart: app vs. copy path */
         static LONG logged;
         const LONG nf = InterlockedIncrement(&logged);
         if (nf <= 4) {
            const UINT32 *c = (const UINT32 *)(vgpu_fb.ptr[job.slot] + (SIZE_T)(vgpu_fb.height / 2) * vgpu_fb.pitch[job.slot] +
                                               (SIZE_T)(vgpu_fb.width / 2) * 4);
            TR_LOG("vgpu: fb async frame %ld fence %llu centre=0x%08x", nf, (unsigned long long)job.value, *c);
         }
      }

      if (vgpu_tearcheck_enabled())
         vgpu_tearcheck(vgpu_fb.ptr[job.slot] + (SIZE_T)job.y0 * vgpu_fb.pitch[job.slot] + (SIZE_T)job.x0 * 4,
                        vgpu_fb.pitch[job.slot], job.x1 - job.x0, job.y1 - job.y0, vgpu_fb.format);

      VIOGPU_ESCAPE esc;
      memset(&esc, 0, sizeof(esc));
      esc.Type = VIOGPU_FB_PRESENT;
      esc.DataLength = sizeof(esc.FbPresent);
      esc.FbPresent.Pixels = VioGpuUmPtr(vgpu_fb.ptr[job.slot] + (SIZE_T)job.y0 * vgpu_fb.pitch[job.slot] +
                                         (SIZE_T)job.x0 * 4);
      esc.FbPresent.Width = (ULONG)(job.x1 - job.x0);
      esc.FbPresent.Height = (ULONG)(job.y1 - job.y0);
      esc.FbPresent.Pitch = vgpu_fb.pitch[job.slot];
      esc.FbPresent.Format = vgpu_fb.format;
      esc.FbPresent.DstX = (ULONG)job.x0;
      esc.FbPresent.DstY = (ULONG)job.y0;
      HRESULT hr = tritonKmEscape(&vgpu_fb.km, &esc);
      if (FAILED(hr) || esc.FbPresent.NeedFull)
         InterlockedExchange(&vgpu_fb.worker_need_full, 1);
      QueryPerformanceCounter(&done);
      vgpu_fb_async_stats((UINT64)(job.x1 - job.x0) * (UINT64)(job.y1 - job.y0),
                          (UINT64)vgpu_fb.width * vgpu_fb.height, &job.queued, &ready, &done);

finish_job:
      EnterCriticalSection(&vgpu_fb.lock);
      vgpu_fb.busy[job.slot] = false;
      vgpu_fb.head = (vgpu_fb.head + 1) % VGPU_FB_RING;
      vgpu_fb.count--;
      WakeAllConditionVariable(&vgpu_fb.cv_done);
   }
   LeaveCriticalSection(&vgpu_fb.lock);
   if (timer)
      CloseHandle(timer);
   return 0;
}

/* Stops the worker after it drained its queue and frees everything. */
static void
vgpu_fb_reset(void)
{
   if (vgpu_fb.thread) {
      EnterCriticalSection(&vgpu_fb.lock);
      vgpu_fb.stop = true;
      WakeAllConditionVariable(&vgpu_fb.cv_job);
      LeaveCriticalSection(&vgpu_fb.lock);
      WaitForSingleObject(vgpu_fb.thread, INFINITE);
      CloseHandle(vgpu_fb.thread);
   }
   for (UINT i = 0; i < VGPU_FB_RING; i++)
      if (vgpu_fb.ring[i])
         ID3D11Texture2D_Release(vgpu_fb.ring[i]);
   if (vgpu_fb.fence)
      ID3D11Fence_Release(vgpu_fb.fence);
   if (vgpu_fb.staging)
      ID3D11Texture2D_Release(vgpu_fb.staging);
   const bool lock_init = vgpu_fb.lock_init;
   const bool async_failed = vgpu_fb.async_failed;
   CRITICAL_SECTION lock = vgpu_fb.lock;
   memset(&vgpu_fb, 0, sizeof(vgpu_fb));
   vgpu_fb.lock = lock;
   vgpu_fb.lock_init = lock_init;
   vgpu_fb.async_failed = async_failed;
}

/* Called from DestroyDevice before the device's state is torn down. */
void
vgpuFbDeviceDestroy(PTRITON_DEVICE pD)
{
   if (vgpu_fb.dev == pD) {
      vgpu_fb_reset();
      vgpu_fb.async_failed = false;
   }
}

/* Ring textures (persistently mapped: the pointer of one blocking Map at
 * creation stays valid), private fence and worker thread. */
static bool
vgpu_fb_async_setup(PTRITON_DEVICE pD, const D3D11_TEXTURE2D_DESC *sd)
{
   if (vgpu_fb.async_failed || !pD->pCtx4)
      return false;
   ID3D11Device5 *dev5 = NULL;
   if (FAILED(ID3D11Device1_QueryInterface(pD->pDev1, &IID_ID3D11Device5, (void **)&dev5)))
      goto fail;
   HRESULT hr = ID3D11Device5_CreateFence(dev5, 0, D3D11_FENCE_FLAG_NONE, &IID_ID3D11Fence, (void **)&vgpu_fb.fence);
   ID3D11Device5_Release(dev5);
   if (FAILED(hr)) {
      vgpu_fb.fence = NULL;
      goto fail;
   }
   for (UINT i = 0; i < VGPU_FB_RING; i++) {
      D3D11_MAPPED_SUBRESOURCE m;
      if (FAILED(ID3D11Device1_CreateTexture2D(pD->pDev1, sd, NULL, &vgpu_fb.ring[i]))) {
         vgpu_fb.ring[i] = NULL;
         goto fail;
      }
      if (FAILED(ID3D11DeviceContext1_Map(pD->pCtx1, (ID3D11Resource *)vgpu_fb.ring[i], 0, D3D11_MAP_READ, 0, &m)))
         goto fail;
      vgpu_fb.ptr[i] = m.pData;
      vgpu_fb.pitch[i] = m.RowPitch;
      ID3D11DeviceContext1_Unmap(pD->pCtx1, (ID3D11Resource *)vgpu_fb.ring[i], 0);
   }
   if (!vgpu_fb.lock_init) {
      InitializeCriticalSection(&vgpu_fb.lock);
      vgpu_fb.lock_init = true;
   }
   InitializeConditionVariable(&vgpu_fb.cv_job);
   InitializeConditionVariable(&vgpu_fb.cv_done);
   tritonKmInit(&vgpu_fb.km, pD->Km.hRTAdapter, pD->Km.hRTDevice, pD->Km.pCallbacks);
   vgpu_fb.thread = CreateThread(NULL, 0, vgpu_fb_worker, NULL, 0, NULL);
   if (!vgpu_fb.thread)
      goto fail;
   SetThreadPriority(vgpu_fb.thread, THREAD_PRIORITY_ABOVE_NORMAL);
   TR_LOG("vgpu: fb presents asynchronous (%u slots, %ux%u fmt=%u)", VGPU_FB_RING, sd->Width, sd->Height, (UINT)sd->Format);
   return true;

fail:
   TR_LOG("vgpu: fb async setup failed; synchronous fb presents");
   for (UINT i = 0; i < VGPU_FB_RING; i++) {
      if (vgpu_fb.ring[i])
         ID3D11Texture2D_Release(vgpu_fb.ring[i]);
      vgpu_fb.ring[i] = NULL;
   }
   if (vgpu_fb.fence)
      ID3D11Fence_Release(vgpu_fb.fence);
   vgpu_fb.fence = NULL;
   vgpu_fb.async_failed = true;
   return false;
}

/* Queues the readback of the box and hands it to the worker.  Takes a free
 * slot; with none free, a queued job the worker has not started whose box lies
 * inside this one is dropped and its slot reused (the newer frame covers it),
 * like a sync-interval-0 flip queue.  Otherwise it waits for the worker.
 * FALSE: present synchronously (no slot within 1 s). */
static bool
vgpu_fb_async_present(PTRITON_DEVICE pD, PTRITON_RESOURCE src, LONG x0, LONG y0, LONG x1, LONG y1)
{
   UINT slot = VGPU_FB_RING;
   EnterCriticalSection(&vgpu_fb.lock);
   for (;;) {
      for (UINT i = 0; i < VGPU_FB_RING && slot == VGPU_FB_RING; i++)
         if (!vgpu_fb.busy[i])
            slot = i;
      if (slot == VGPU_FB_RING && vgpu_fb.count >= 2) {
         /* the head job may be in progress; the newest queued one is not */
         struct vgpu_fb_job *last = &vgpu_fb.jobs[(vgpu_fb.head + vgpu_fb.count - 1) % VGPU_FB_RING];
         if (last->x0 >= x0 && last->y0 >= y0 && last->x1 <= x1 && last->y1 <= y1) {
            slot = last->slot; /* stays busy: now owned by this present */
            vgpu_fb.count--;
            vgpu_fb.dropped++;
         }
      }
      if (slot != VGPU_FB_RING)
         break;
      if (!SleepConditionVariableCS(&vgpu_fb.cv_done, &vgpu_fb.lock, 1000)) {
         LeaveCriticalSection(&vgpu_fb.lock);
         TR_LOG("vgpu: fb async: no free slot after 1 s");
         return false;
      }
   }
   vgpu_fb.busy[slot] = true;
   LeaveCriticalSection(&vgpu_fb.lock);

   struct vgpu_fb_job job = { .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1, .slot = slot };
   QueryPerformanceCounter(&job.queued);
   D3D11_BOX box = { (UINT)x0, (UINT)y0, 0, (UINT)x1, (UINT)y1, 1 };
   ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, (ID3D11Resource *)vgpu_fb.ring[slot], 0, (UINT)x0,
                                              (UINT)y0, 0, src->pResource, 0, &box);
   job.value = ++vgpu_fb.fence_value;
   ID3D11DeviceContext4_Signal(pD->pCtx4, vgpu_fb.fence, job.value);
   ID3D11DeviceContext1_Flush(pD->pCtx1);

   EnterCriticalSection(&vgpu_fb.lock);
   vgpu_fb.jobs[(vgpu_fb.head + vgpu_fb.count) % VGPU_FB_RING] = job;
   vgpu_fb.count++;
   WakeConditionVariable(&vgpu_fb.cv_job);
   LeaveCriticalSection(&vgpu_fb.lock);
   vgpu_fb.need_full = false;
   return true;
}

/* Copies the changed part of the frame (the bounding box of the DXGI dirty rects, or the whole
 * frame) into the KMD framebuffer: only that box is read back, copied and uploaded to the host. */
void
vgpuFbPresent(PTRITON_DEVICE pD, PTRITON_RESOURCE src, const RECT *rects, UINT nrects)
{
   if (!src->pResource || !pD->pDev1 || !pD->pCtx1 || vgpu_blob_scanout())
      return;

   ID3D11Texture2D *tex = (ID3D11Texture2D *)src->pResource;
   D3D11_TEXTURE2D_DESC d;
   ID3D11Texture2D_GetDesc(tex, &d);
   if (d.SampleDesc.Count != 1)
      return;

   if (vgpu_fb.dev != pD || vgpu_fb.width != d.Width || vgpu_fb.height != d.Height ||
       vgpu_fb.format != d.Format) {
      if (vgpu_fb.dev != pD)
         vgpu_fb.async_failed = false;
      vgpu_fb_reset();
      D3D11_TEXTURE2D_DESC sd = d;
      sd.MipLevels = 1;
      sd.ArraySize = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      sd.MiscFlags = 0;
      HRESULT hr = ID3D11Device1_CreateTexture2D(pD->pDev1, &sd, NULL, &vgpu_fb.staging);
      if (FAILED(hr)) {
         TR_LOG("vgpu: fb present: staging %ux%u fmt=%u failed 0x%08lx", d.Width, d.Height,
                d.Format, hr);
         vgpu_fb.staging = NULL;
         return;
      }
      vgpu_fb.dev = pD;
      vgpu_fb.width = d.Width;
      vgpu_fb.height = d.Height;
      vgpu_fb.format = d.Format;
      vgpu_fb.need_full = true;
      vgpu_fb.async = vgpu_fb_async_enabled() && vgpu_fb_async_setup(pD, &sd);
   }
   if (InterlockedExchange(&vgpu_fb.worker_need_full, 0))
      vgpu_fb.need_full = true;

   /* bounding box of the dirty rects, clipped to the frame; whole frame when unknown */
   LONG x0 = 0, y0 = 0, x1 = (LONG)d.Width, y1 = (LONG)d.Height;
   if (rects && nrects && !vgpu_fb.need_full) {
      x0 = (LONG)d.Width, y0 = (LONG)d.Height, x1 = 0, y1 = 0;
      for (UINT i = 0; i < nrects; i++) {
         x0 = min(x0, max(rects[i].left, 0L));
         y0 = min(y0, max(rects[i].top, 0L));
         x1 = max(x1, min(rects[i].right, (LONG)d.Width));
         y1 = max(y1, min(rects[i].bottom, (LONG)d.Height));
      }
      if (x1 <= x0 || y1 <= y0)
         return; /* nothing visible changed */
   }

   if (vgpu_fb.async && vgpu_fb_async_present(pD, src, x0, y0, x1, y1))
      return;

   LARGE_INTEGER t[3];
   QueryPerformanceCounter(&t[0]);
   D3D11_BOX box = { (UINT)x0, (UINT)y0, 0, (UINT)x1, (UINT)y1, 1 };
   ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, (ID3D11Resource *)vgpu_fb.staging, 0,
                                              (UINT)x0, (UINT)y0, 0, src->pResource, 0, &box);
   D3D11_MAPPED_SUBRESOURCE m;
   HRESULT hr = ID3D11DeviceContext1_Map(pD->pCtx1, (ID3D11Resource *)vgpu_fb.staging, 0,
                                         D3D11_MAP_READ, 0, &m);
   if (FAILED(hr)) {
      TR_LOG("vgpu: fb present: map failed 0x%08lx", hr);
      return;
   }

   QueryPerformanceCounter(&t[1]);
   if (vgpu_tearcheck_enabled())
      vgpu_tearcheck((const uint8_t *)m.pData + (SIZE_T)y0 * m.RowPitch + (SIZE_T)x0 * 4, m.RowPitch, x1 - x0,
                     y1 - y0, d.Format);

   VIOGPU_ESCAPE esc;
   memset(&esc, 0, sizeof(esc));
   esc.Type = VIOGPU_FB_PRESENT;
   esc.DataLength = sizeof(esc.FbPresent);
   esc.FbPresent.Pixels = VioGpuUmPtr((const uint8_t *)m.pData + (SIZE_T)y0 * m.RowPitch + (SIZE_T)x0 * 4);
   esc.FbPresent.Width = (ULONG)(x1 - x0);
   esc.FbPresent.Height = (ULONG)(y1 - y0);
   esc.FbPresent.Pitch = m.RowPitch;
   esc.FbPresent.Format = d.Format;
   esc.FbPresent.DstX = (ULONG)x0;
   esc.FbPresent.DstY = (ULONG)y0;
   hr = tritonKmEscape(&pD->Km, &esc);
   ID3D11DeviceContext1_Unmap(pD->pCtx1, (ID3D11Resource *)vgpu_fb.staging, 0);
   QueryPerformanceCounter(&t[2]);
   vgpu_fb.need_full = FAILED(hr) || esc.FbPresent.NeedFull;
   vgpu_fb_stats((UINT64)(x1 - x0) * (UINT64)(y1 - y0), (UINT64)d.Width * d.Height, t);

   static LONG failures;
   if (FAILED(hr) && InterlockedIncrement(&failures) <= 3)
      TR_LOG("vgpu: fb present escape failed 0x%08lx (%ux%u)", hr, d.Width, d.Height);
}

/* ---- blt-model windowed presents ---------------------------------------- */

HANDLE
vgpuBltCopyContextLocked(PTRITON_DEVICE pD)
{
   if (pD->bltContextTried)
      return pD->hBltContext;
   pD->bltContextTried = TRUE;
   WCHAR enabled[2];
   if ((GetEnvironmentVariableW(L"VGPU_D3D11_BLT_COPY_NODE", enabled, ARRAYSIZE(enabled)) == 1 &&
        enabled[0] == L'0') || !pD->KTCallbacks.pfnCreateContextVirtualCb ||
       !pD->KTCallbacks.pfnDestroyContextCb)
      return NULL;

   VIOGPU_ESCAPE esc = { .Type = VIOGPU_BLT_COPY_NODE, .DataLength = sizeof(esc.Id) };
   HRESULT hr = tritonKmEscape(&pD->Km, &esc);
   if (FAILED(hr) || !esc.Id) {
      fprintf(stderr, "Triton BLT copy node unavailable, query=0x%08lx\n", (unsigned long)hr);
      return NULL;
   }

   D3DDDICB_CREATECONTEXTVIRTUAL context = { .NodeOrdinal = esc.Id, .EngineAffinity = 1 };
   hr = pD->KTCallbacks.pfnCreateContextVirtualCb(pD->hRTDevice.handle, &context);
   if (SUCCEEDED(hr))
      pD->hBltContext = context.hContext;
   fprintf(stderr, "Triton BLT copy node=%lu context=%p creation=0x%08lx\n",
           (unsigned long)esc.Id, pD->hBltContext, (unsigned long)hr);
   return pD->hBltContext;
}

/* A blt-model present reaches DWM through the KMD: GenerateBltPresent copies
 * the source allocation into DWM's redirection surface (a guest-memory
 * "coherent" virgl 3D resource) with a virgl copy on the host.  That copy
 * cannot read Venus memory, so present from a coherent virgl 3D allocation
 * instead, filled on the CPU from the finished frame: the KMD then emits
 * TRANSFER_TO_HOST + copy, the path ordinary windows already use.
 * Called under tritonPresentLock. */

void
vgpuBltSourceRelease(PTRITON_DEVICE pD, PTRITON_RESOURCE r)
{
   if (r->pVgpuStaging) {
      ID3D11Texture2D_Release(r->pVgpuStaging);
      r->pVgpuStaging = NULL;
   }
   for (UINT i = 0; i < VGPU_BLT_SOURCE_RING; i++) {
      if (r->hVgpuCoherent[i] && pD && pD->KTCallbacks.pfnDeallocateCb) {
         D3DDDICB_DEALLOCATE da;
         memset(&da, 0, sizeof(da));
         da.NumAllocations = 1;
         da.HandleList = &r->hVgpuCoherent[i];
         pD->KTCallbacks.pfnDeallocateCb(pD->hRTDevice.handle, &da);
      }
      r->hVgpuCoherent[i] = 0;
   }
   r->vgpuCoherentNext = 0;
   r->vgpuCoherentW = r->vgpuCoherentH = 0;
}

static bool
vgpu_is_rgba8(DXGI_FORMAT f)
{
   return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
          f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}

static bool
vgpu_is_bgra8(DXGI_FORMAT f)
{
   return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
          f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8X8_UNORM ||
          f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_TYPELESS;
}

/* VGPU_STATS_EVERY=<n> overrides the 600-frame interval of both statistics. */
static UINT
vgpu_stats_every(void)
{
   static UINT every;
   if (!every) {
      const char *e = getenv("VGPU_STATS_EVERY");
      every = (e && atoi(e) > 1) ? (UINT)atoi(e) : 600;
   }
   return every;
}

/* Time spent after the GPU gate: the framebuffer copy (scanout presents) and
 * the runtime's present callback, where dxgkrnl throttles the caller; logged
 * every 300 presents of each kind. */
void
vgpuPresentTailStats(BOOL windowed, const LARGE_INTEGER *t1, const LARGE_INTEGER *t2, const LARGE_INTEGER *t3)
{
   if (windowed && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Blt11 tail setup=%lld callback=%lld", t2->QuadPart - t1->QuadPart, t3->QuadPart - t2->QuadPart);
   static LARGE_INTEGER freq;
   static double fb[2], cb[2], cbmax[2];
   static UINT n[2];
   const int k = windowed ? 1 : 0;
   if (!freq.QuadPart)
      QueryPerformanceFrequency(&freq);
   const double us = 1e6 / (double)freq.QuadPart;
   const double c = (double)(t3->QuadPart - t2->QuadPart) * us;
   fb[k] += (double)(t2->QuadPart - t1->QuadPart) * us;
   cb[k] += c;
   if (c > cbmax[k])
      cbmax[k] = c;
   if (++n[k] == 300) {
      TR_LOG("vgpu: %s present tail n=300 avg us: fb=%u cb=%u (max %u)", windowed ? "windowed" : "scanout",
             (UINT)(fb[k] / 300), (UINT)(cb[k] / 300), (UINT)cbmax[k]);
      fb[k] = cb[k] = cbmax[k] = 0;
      n[k] = 0;
   }
}

static LONG vgpu_blt_pool_fallbacks;

void
vgpuPresentStats(UINT flags, PTRITON_RESOURCE src, BOOL readback, BOOL relay,
                 const LARGE_INTEGER *t0, const LARGE_INTEGER *t1)
{
   const BOOL windowed = !src->IsPresentable;
   if (vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"%ls prepare flags=0x%x ticks=%lld route=%ls size=%ux%u fmt=%u companion=%u shared=%u misc=0x%x",
                       windowed ? L"Blt11" : L"Scanout11",
                       flags, t1->QuadPart - t0->QuadPart, readback ? L"readback" : relay ? L"relay" : L"direct",
                       src->Width, src->Height, src->Format,
                       src->pPresentCompanion && (windowed || vgpuBlobScanout()), src->IsShared, src->MiscFlags);
   static LARGE_INTEGER freq, last;
   static double gate, gap;
   static UINT n, blt, flip, other;
   if (!windowed) {
      /* scanout presents (DWM): own counters, logged every 300 */
      static LARGE_INTEGER plast;
      static double pgate, pgap;
      static UINT pn;
      if (!freq.QuadPart)
         QueryPerformanceFrequency(&freq);
      const double pus = 1e6 / (double)freq.QuadPart;
      pgate += (double)(t1->QuadPart - t0->QuadPart) * pus;
      if (plast.QuadPart)
         pgap += (double)(t0->QuadPart - plast.QuadPart) * pus;
      plast = *t1;
      if (++pn == 300) {
         TR_LOG("vgpu: scanout present stats n=%u avg us: gate=%u gap=%u (%.1f fps)", pn, (UINT)(pgate / pn),
                (UINT)(pgap / (pn - 1)), 1e6 * (pn - 1) / (pgap ? pgap : 1));
         pgate = pgap = 0;
         pn = 0;
      }
      return;
   }
   if (!freq.QuadPart)
      QueryPerformanceFrequency(&freq);
   const double us = 1e6 / (double)freq.QuadPart;
   gate += (double)(t1->QuadPart - t0->QuadPart) * us;
   if (last.QuadPart)
      gap += (double)(t0->QuadPart - last.QuadPart) * us;
   last = *t1;
   if (flags & 0x1)
      blt++;
   else if (flags & 0x2)
      flip++;
   else
      other++;
   if (++n == vgpu_stats_every()) {
      const LONG fallbacks = InterlockedExchange(&vgpu_blt_pool_fallbacks, 0);
      TR_LOG("vgpu: present stats n=%u blt=%u flip=%u other=%u pool_fallback=%ld avg us: gate=%u gap=%u",
             n, blt, flip, other, fallbacks,
             (UINT)(gate / n), (UINT)(gap / (n - 1)));
      gate = gap = 0;
      n = blt = flip = other = 0;
   }
}

/* VGPU_BLT_STATS: per-process averages of the blt-source stages, every 600 frames.
 * wait = GPU copy + Map (stall), lock = pfnLockCb, copy = CPU row copy,
 * unlock = Unlock + Unmap, gap = time between successive blt presents. */
static void
vgpu_blt_stats(UINT w, UINT h, const LARGE_INTEGER bt[5])
{
   static LARGE_INTEGER freq, last;
   static double acc[5];
   static UINT n;
   if (!freq.QuadPart)
      QueryPerformanceFrequency(&freq);
   const double ms = 1000.0 / (double)freq.QuadPart;
   for (int i = 0; i < 4; i++)
      acc[i] += (double)(bt[i + 1].QuadPart - bt[i].QuadPart) * ms;
   if (last.QuadPart)
      acc[4] += (double)(bt[0].QuadPart - last.QuadPart) * ms;
   last = bt[4];
   if (++n == vgpu_stats_every()) {
      /* integer microseconds: TR_LOG has no floating-point formatting */
      TR_LOG("vgpu: blt stats %ux%u avg us: wait=%u lock=%u copy=%u unlock=%u gap=%u",
             w, h, (UINT)(acc[0] * 1000 / n), (UINT)(acc[1] * 1000 / n), (UINT)(acc[2] * 1000 / n),
             (UINT)(acc[3] * 1000 / n), (UINT)(acc[4] * 1000 / (n - 1)));
      memset(acc, 0, sizeof(acc));
      n = 0;
   }
}

ULONGLONG
vgpuMintAllocCookie(void)
{
   static volatile LONG counter;
   return ((ULONGLONG)GetCurrentProcessId() << 32) | 0x80000000u |
          ((UINT)InterlockedIncrement(&counter) & 0x7fffffffu);
}

/* One coherent virgl 3D allocation for blt sources (see vgpuBltSource); 0 on failure. */
static D3DKMT_HANDLE
vgpu_blt_coherent_alloc(PTRITON_DEVICE pD, UINT width, UINT height)
{
   /* The trailing lookup cookie makes the KMD's DxgkDdiOpenAllocation
    * resolve THIS allocation; without one it falls back to the KMT handle
    * map, where a stale entry with the same handle value (another
    * process's allocation) wins and the blt reads the wrong surface.
    * Bit 31 keeps these apart from Venus' per-process cookie counter. */
   VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX axe;
   memset(&axe, 0, sizeof(axe));
   axe.LookupCookie = vgpuMintAllocCookie();
   VIOGPU_CREATE_ALLOCATION_EXCHANGE *ax = &axe.Base;
   vgpuInitBltAllocation(ax, width, height);

   D3DDDI_ALLOCATIONINFO2 ai;
   memset(&ai, 0, sizeof(ai));
   ai.pPrivateDriverData = &axe;
   ai.PrivateDriverDataSize = sizeof(axe);
   D3DDDICB_ALLOCATE cb;
   memset(&cb, 0, sizeof(cb));
   cb.NumAllocations = 1;
   cb.pAllocationInfo2 = &ai;
   HRESULT hr = pD->KTCallbacks.pfnAllocateCb(pD->hRTDevice.handle, &cb);
   if (FAILED(hr) || !ai.hAllocation) {
      static LONG n;
      if (InterlockedIncrement(&n) <= 3)
         TR_LOG("vgpu: blt source: coherent %ux%u allocation failed 0x%08lx", width, height, hr);
      return 0;
   }
   tritonKmRequestResidency(&pD->Km, ai.hAllocation);
   /* GpuMmu: the KMD attaches a TYPE_3D allocation's guest pages to the
    * host resource only from UPDATE_PAGE_TABLE, i.e. once it has a GPU VA.
    * Without one the host resource has no backing and every TRANSFER of
    * the blt present fails ("Illegal resource"). */
   if (pD->KTCallbacks.pfnMapGpuVirtualAddressCb && pD->Km.hPagingQueue) {
      D3DDDI_MAPGPUVIRTUALADDRESS mv;
      memset(&mv, 0, sizeof(mv));
      mv.hPagingQueue = pD->Km.hPagingQueue;
      mv.hAllocation = ai.hAllocation;
      mv.SizeInPages = (ax->Size + 4095) / 4096;
      mv.Protection.Write = 1;
      HRESULT mhr = pD->KTCallbacks.pfnMapGpuVirtualAddressCb(pD->hRTDevice.handle, &mv);
      if (mhr == E_PENDING && pD->Km.PagingFenceVa) {
         const ULONGLONG deadline = GetTickCount64() + 5000;
         while (*pD->Km.PagingFenceVa < mv.PagingFenceValue && GetTickCount64() < deadline)
            Sleep(0);
      }
      TR_LOG("vgpu: blt source: alloc=0x%x %ux%u map hr=0x%08lx va=0x%llx",
             ai.hAllocation, width, height, mhr, (unsigned long long)mv.VirtualAddress);
   } else {
      TR_LOG("vgpu: blt source: no GPU VA map (cb=%p queue=0x%x)",
             pD->KTCallbacks.pfnMapGpuVirtualAddressCb, pD->Km.hPagingQueue);
   }
   return ai.hAllocation;
}

typedef NTSTATUS (WINAPI *vgpu_mark_bar_write)(VkQueue, uint64_t *);

struct vgpu_bar_blt {
   struct vgpu_blt_convert conversion;
   UINT width, height;
   VkDevice device;
   VkQueue queue;
   VkBuffer buffer;
   VkDeviceMemory memory;
   VkCommandPool pool;
   VkCommandBuffer command;
   VkFence fence;
   ID3D11Resource *source;
   PFN_vkGetFenceStatus fence_status;
   PFN_vkWaitForFences fence_wait;
   vgpu_mark_bar_write mark_write;
   BOOL device_lost;
   HANDLE reusable;
   D3DKMT_HANDLE allocation;
   VIOGPU_CREATE_ALLOCATION_ALIAS alias;
   UINT64 serial;
   PFN_vkGetDeviceProcAddr get_proc;
};

static BOOL
vgpu_bar_gpu_idle(struct vgpu_bar_blt *slot, BOOL teardown)
{
   if (!slot->source)
      return teardown || !slot->device_lost;

   const VkResult result = teardown
      ? slot->fence_wait(slot->device, 1, &slot->fence, VK_TRUE, UINT64_MAX)
      : slot->fence_status(slot->device, slot->fence);
   if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST)
      return FALSE;

   ID3D11Resource_Release(slot->source);
   slot->source = NULL;
   slot->device_lost = result == VK_ERROR_DEVICE_LOST;
   return teardown || !slot->device_lost;
}

static void
vgpu_deallocate_d3d11_bar_alias(PTRITON_DEVICE dev, D3DKMT_HANDLE allocation)
{
   if (!allocation)
      return;
   D3DDDICB_DEALLOCATE request = {.NumAllocations = 1, .HandleList = &allocation};
   HRESULT hr = dev->KTCallbacks.pfnDeallocateCb(dev->hRTDevice.handle, &request);
   if (FAILED(hr))
      TR_LOG("vgpu: BAR blt alias deallocate failed 0x%08lx", (unsigned long)hr);
}

static BOOL
vgpu_set_d3d11_bar_alias(PTRITON_DEVICE dev, struct vgpu_bar_blt *slot,
                        const VIOGPU_CREATE_ALLOCATION_ALIAS *alias)
{
   D3DDDI_ALLOCATIONINFO2 info = {.pPrivateDriverData = alias, .PrivateDriverDataSize = sizeof(*alias)};
   D3DDDICB_ALLOCATE request = {.NumAllocations = 1, .pAllocationInfo2 = &info};
   const HRESULT hr = dev->KTCallbacks.pfnAllocateCb(dev->hRTDevice.handle, &request);
   if (FAILED(hr) || !info.hAllocation || FAILED(tritonKmRequestResidency(&dev->Km, info.hAllocation))) {
      vgpu_deallocate_d3d11_bar_alias(dev, info.hAllocation);
      return FALSE;
   }

   vgpu_deallocate_d3d11_bar_alias(dev, slot->allocation);
   slot->allocation = info.hAllocation;
   slot->alias = *alias;
   return TRUE;
}

static void
vgpu_destroy_d3d11_bar_blt(PTRITON_DEVICE dev, struct vgpu_bar_blt *slot)
{
   if (!slot)
      return;

   // DXVK does not track the image reference for our raw Vulkan submission.
   if (!vgpu_bar_gpu_idle(slot, TRUE))
      return;

   if (slot->allocation && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Blt11 pool destroy allocation=0x%x serial=%llu", slot->allocation, slot->serial);
   vgpu_deallocate_d3d11_bar_alias(dev, slot->allocation);
   if (slot->reusable)
      CloseHandle(slot->reusable);
   if (slot->get_proc) {
      const VkDevice d = slot->device;
#define BAR_DESTROY(name, handle) \
      if (slot->handle) ((PFN_##name)slot->get_proc(d, #name))(d, slot->handle, NULL)
      BAR_DESTROY(vkDestroyFence, fence);
      BAR_DESTROY(vkDestroyCommandPool, pool);
      vgpu_blt_convert_destroy(&slot->conversion);
      BAR_DESTROY(vkDestroyBuffer, buffer);
      BAR_DESTROY(vkFreeMemory, memory);
#undef BAR_DESTROY
   }
   HeapFree(GetProcessHeap(), 0, slot);
}

void
vgpuDestroyD3D11BarBlts(PTRITON_DEVICE dev)
{
   for (UINT i = 0; i < ARRAYSIZE(dev->barBlts); ++i) {
      vgpu_destroy_d3d11_bar_blt(dev, dev->barBlts[i]);
      dev->barBlts[i] = NULL;
   }
}

static struct vgpu_bar_blt *
vgpu_init_d3d11_bar_blt(PTRITON_DEVICE dev, vgpu_interop *interop, UINT width, UINT height,
                       UINT activeWidth, UINT activeHeight)
{
   const HMODULE vulkan = GetModuleHandleW(L"vulkan-1.dll");
   const HMODULE icd = dev->Km.VenusModule;
   vgpu_mark_bar_write mark_write = icd ? (void *)GetProcAddress(icd, "vgpuVenusMarkBarWrite") : NULL;
#ifndef _WIN64
   if (icd && !mark_write)
      mark_write = (void *)GetProcAddress(icd, "vgpuVenusMarkBarWrite@8");
#endif
   if (!mark_write)
      return NULL;

   PFN_vkGetInstanceProcAddr gipa = vulkan ? (void *)GetProcAddress(vulkan, "vkGetInstanceProcAddr") : NULL;
   if (!gipa || !dev->KTCallbacks.pfnDeallocateCb)
      return NULL;

   struct vgpu_bar_blt *slot = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*slot));
   if (!slot)
      return NULL;
   slot->width = width;
   slot->height = height;
   slot->mark_write = mark_write;

   VkInstance inst;
   VkPhysicalDevice physical;
   uint32_t family;
   interop->lpVtbl->GetVulkanHandles(interop, &inst, &physical, &slot->device);
   interop->lpVtbl->GetSubmissionQueue(interop, &slot->queue, &family);
   slot->get_proc = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
   PFN_vkGetPhysicalDeviceMemoryProperties get_memory =
      (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
   if (!slot->get_proc || !get_memory)
      goto fail;

   const VkDevice d = slot->device;
   slot->fence_status = (PFN_vkGetFenceStatus)slot->get_proc(d, "vkGetFenceStatus");
   slot->fence_wait = (PFN_vkWaitForFences)slot->get_proc(d, "vkWaitForFences");
   if (!slot->fence_status || !slot->fence_wait)
      goto fail;
#define BAR_LOAD(name) PFN_##name name = (PFN_##name)slot->get_proc(d, #name); if (!name) goto fail
   BAR_LOAD(vkCreateBuffer);
   BAR_LOAD(vkAllocateMemory);
   BAR_LOAD(vkBindBufferMemory);
   BAR_LOAD(vkGetBufferMemoryRequirements);
   BAR_LOAD(vkGetMemoryWin32HandleKHR);
   BAR_LOAD(vkCreateCommandPool);
   BAR_LOAD(vkAllocateCommandBuffers);
   BAR_LOAD(vkCreateFence);
#undef BAR_LOAD

   const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT;
   const VkExternalMemoryBufferCreateInfo external = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = type,
   };
   const VkBufferCreateInfo buffer = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external,
      .size = (UINT64)width * height * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
   };
   if (vkCreateBuffer(d, &buffer, NULL, &slot->buffer) != VK_SUCCESS)
      goto fail;

   VkMemoryRequirements requirements;
   VkPhysicalDeviceMemoryProperties properties;
   vkGetBufferMemoryRequirements(d, slot->buffer, &requirements);
   get_memory(physical, &properties);
   const VkMemoryPropertyFlags needed =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   UINT index = 0;
   while (index < properties.memoryTypeCount &&
          (!(requirements.memoryTypeBits & (1u << index)) || (properties.memoryTypes[index].propertyFlags & needed) != needed))
      ++index;
   if (index == properties.memoryTypeCount)
      goto fail;

   if (vgpuPresentTraceEnabled()) {
      const VkMemoryType chosen = properties.memoryTypes[index];
      vgpuPresentTrace(L"Blt11 memory size=%ux%u type=%u flags=0x%x heap=%u heap_flags=0x%x",
                       width, height, index, chosen.propertyFlags, chosen.heapIndex,
                       properties.memoryHeaps[chosen.heapIndex].flags);
   }

   const VkMemoryDedicatedAllocateInfo dedicated = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = slot->buffer,
   };
   const VkExportMemoryAllocateInfo export = {
      .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &dedicated, .handleTypes = type,
   };
   const VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &export,
      .allocationSize = requirements.size, .memoryTypeIndex = index,
   };
   if (vkAllocateMemory(d, &allocation, NULL, &slot->memory) != VK_SUCCESS ||
       vkBindBufferMemory(d, slot->buffer, slot->memory, 0) != VK_SUCCESS)
      goto fail;

   const VkMemoryGetWin32HandleInfoKHR handle = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, .memory = slot->memory, .handleType = type,
   };
   HANDLE shared;
   VIOGPU_CREATE_ALLOCATION_ALIAS alias;
   if (vkGetMemoryWin32HandleKHR(d, &handle, &shared) != VK_SUCCESS ||
       !vgpuPrepareBarBltAlias(&dev->Km, shared, width, height, width * 4, 0, &alias))
      goto fail;

   if (width != activeWidth || height != activeHeight)
      vgpuResizeBarBltAlias(&alias, activeWidth, activeHeight);
   if (!vgpu_set_d3d11_bar_alias(dev, slot, &alias))
      goto fail;

   const VkCommandPoolCreateInfo pool = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
   };
   if (vkCreateCommandPool(d, &pool, NULL, &slot->pool) != VK_SUCCESS)
      goto fail;
   const VkCommandBufferAllocateInfo commands = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = slot->pool, .commandBufferCount = 1,
   };
   const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (vkAllocateCommandBuffers(d, &commands, &slot->command) != VK_SUCCESS ||
       vkCreateFence(d, &fence, NULL, &slot->fence) != VK_SUCCESS)
      goto fail;

   slot->reusable = CreateEventW(NULL, TRUE, TRUE, NULL);
   if (slot->reusable)
      return slot;
fail:
   vgpu_destroy_d3d11_bar_blt(dev, slot);
   return NULL;
}

static BOOL
vgpu_copy_d3d11_bar_blt(struct vgpu_bar_blt *slot, vgpu_interop *interop, ID3D11Resource *source,
                       VkImage image, VkImageLayout layout, UINT width, UINT height, BOOL convert, uint64_t *token)
{
   const VkDevice d = slot->device;
#define BAR_LOAD(name) PFN_##name name = (PFN_##name)slot->get_proc(d, #name); if (!name) return FALSE
   BAR_LOAD(vkResetCommandPool);
   BAR_LOAD(vkResetFences);
   BAR_LOAD(vkBeginCommandBuffer);
   BAR_LOAD(vkEndCommandBuffer);
   BAR_LOAD(vkCmdPipelineBarrier);
   BAR_LOAD(vkCmdCopyImageToBuffer);
   BAR_LOAD(vkQueueSubmit);
#undef BAR_LOAD

   const VkCommandBuffer cmd = slot->command;
   const VkCommandBufferBeginInfo begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   if (vkResetCommandPool(d, slot->pool, 0) != VK_SUCCESS ||
       vkResetFences(d, 1, &slot->fence) != VK_SUCCESS ||
       vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
      return FALSE;

   if (convert) {
      vgpu_blt_convert_record(&slot->conversion, cmd, image, layout, slot->buffer, 0, slot->width * 4, width, height);
   } else {
      VkImageMemoryBarrier transition = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           0, NULL, 0, NULL, 1, &transition);
      const VkBufferImageCopy copy = {
         .bufferRowLength = slot->width,
         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, height, 1},
      };
      vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot->buffer, 1, &copy);
      const VkMemoryBarrier host = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
      };
      transition.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      transition.newLayout = layout;
      transition.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      transition.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                           1, &host, 0, NULL, 1, &transition);
   }
   if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
      return FALSE;

   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
   const BOOL trace = vgpuPresentTraceEnabled();
   LARGE_INTEGER start, flushed, submitted, end;
   if (trace)
      QueryPerformanceCounter(&start);
   interop->lpVtbl->FlushRenderingCommands(interop);
   if (trace)
      QueryPerformanceCounter(&flushed);
   interop->lpVtbl->LockSubmissionQueue(interop);
   const VkResult queued = vkQueueSubmit(slot->queue, 1, &submit, slot->fence);
   if (trace)
      QueryPerformanceCounter(&submitted);
   NTSTATUS marked = STATUS_UNSUCCESSFUL;
   if (queued == VK_SUCCESS) {
      ID3D11Resource_AddRef(source);
      slot->source = source;
      marked = slot->mark_write(slot->queue, token);
   }
   interop->lpVtbl->ReleaseSubmissionQueue(interop);
   if (trace) {
      QueryPerformanceCounter(&end);
      vgpuPresentTrace(L"Blt11 GPU size=%ux%u dxvk_flush=%lld queue_submit=%lld marker=%lld token=%llu status=0x%08lx",
                       width, height, flushed.QuadPart - start.QuadPart, submitted.QuadPart - flushed.QuadPart,
                       end.QuadPart - submitted.QuadPart, (unsigned long long)*token, (unsigned long)marked);
   }
   return NT_SUCCESS(marked) && *token;

}

static D3DKMT_HANDLE
vgpu_d3d11_bar_blt(PTRITON_DEVICE dev, ID3D11Resource *source,
                   const D3D11_TEXTURE2D_DESC *desc)
{
   const BOOL rgb10 = desc->Format == DXGI_FORMAT_R10G10B10A2_UNORM && vgpu_rgb10_enabled();
   const BOOL convert = rgb10 || vgpuBltRgba(desc->Format);
   if (desc->SampleDesc.Count != 1 || desc->ArraySize != 1 || desc->MipLevels != 1 ||
       (!convert && !vgpuBltBgra(desc->Format)) ||
       desc->Width > 4096 || desc->Height > 4096)
      return 0;

   struct vgpu_bar_blt *slot = NULL;
   UINT index = ARRAYSIZE(dev->barBlts);
   BOOL largerBusy = FALSE;
   UINT capacityWidth = desc->Width, capacityHeight = desc->Height;
   for (UINT i = 0; i < ARRAYSIZE(dev->barBlts); ++i) {
      struct vgpu_bar_blt *candidate = dev->barBlts[i];
      if (!candidate) {
         index = i;
         continue;
      }
      capacityWidth = vgpuBarExtent(capacityWidth, candidate->width);
      capacityHeight = vgpuBarExtent(capacityHeight, candidate->height);
      const BOOL fits = candidate->width >= desc->Width && candidate->height >= desc->Height;
      if (!candidate->reusable)
         continue;
      if (WaitForSingleObject(candidate->reusable, 0) != WAIT_OBJECT_0 ||
          !vgpu_bar_gpu_idle(candidate, FALSE)) {
         if (fits && (candidate->alias.Base.Base.OptionsShared.width > desc->Width ||
                      candidate->alias.Base.Base.OptionsShared.height > desc->Height))
            largerBusy = TRUE;
         continue;
      }
      if (fits) {
         slot = candidate;
         index = i;
         break;
      }
      if (index == ARRAYSIZE(dev->barBlts))
         index = i;
   }
   if (!slot && (largerBusy || index == ARRAYSIZE(dev->barBlts))) {
      InterlockedIncrement(&vgpu_blt_pool_fallbacks);
      if (vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"Blt11 pool fallback size=%ux%u reason=no-retired-slot", desc->Width, desc->Height);
      return 0;
   }

   vgpu_interop *interop = NULL;
   vgpu_interop_surface *surface = NULL;
   D3DKMT_HANDLE result = 0;
   if (FAILED(ID3D11Device1_QueryInterface(dev->pDev1, &vgpu_IID_IDXGIVkInteropDevice1, (void **)&interop)) ||
       FAILED(ID3D11Resource_QueryInterface(source, &vgpu_IID_IDXGIVkInteropSurface, (void **)&surface)))
      goto done;

   VkImage image;
   VkImageLayout layout;
   VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
   if (FAILED(surface->lpVtbl->GetVulkanImageInfo(surface, &image, &layout, &image_info)) ||
       (rgb10 ? image_info.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32 :
        convert ? (image_info.format != VK_FORMAT_R8G8B8A8_UNORM && image_info.format != VK_FORMAT_R8G8B8A8_SRGB) :
                  (image_info.format != VK_FORMAT_B8G8R8A8_UNORM && image_info.format != VK_FORMAT_B8G8R8A8_SRGB)) ||
       (convert && (image_info.tiling != VK_IMAGE_TILING_OPTIMAL || layout == VK_IMAGE_LAYOUT_UNDEFINED)) ||
       !(image_info.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
      goto done;

   if (!slot) {
      struct vgpu_bar_blt *old = dev->barBlts[index];
      slot = vgpu_init_d3d11_bar_blt(dev, interop, capacityWidth, capacityHeight, desc->Width, desc->Height);
      if (!slot) {
         InterlockedIncrement(&vgpu_blt_pool_fallbacks);
         if (vgpuPresentTraceEnabled())
            vgpuPresentTrace(L"Blt11 pool fallback size=%ux%u reason=allocation", desc->Width, desc->Height);
         goto done;
      }
      dev->barBlts[index] = slot;
      vgpu_destroy_d3d11_bar_blt(dev, old);
   } else if (slot->alias.Base.Base.OptionsShared.width != desc->Width ||
              slot->alias.Base.Base.OptionsShared.height != desc->Height) {
      VIOGPU_CREATE_ALLOCATION_ALIAS alias = slot->alias;
      vgpuResizeBarBltAlias(&alias, desc->Width, desc->Height);
      if (!vgpu_set_d3d11_bar_alias(dev, slot, &alias))
         goto done;
   }
   if (convert && (!slot->conversion.image || slot->conversion.sourceFormat != image_info.format)) {
      VkInstance instance;
      VkPhysicalDevice physical;
      VkDevice device;
      interop->lpVtbl->GetVulkanHandles(interop, &instance, &physical, &device);
      if (!vgpu_blt_convert_init(&slot->conversion, instance, physical, device, slot->width, slot->height, image_info.format))
         goto done;
   }
   uint64_t writeToken = 0;
   if (!vgpu_copy_d3d11_bar_blt(slot, interop, source, image, layout, desc->Width, desc->Height, convert, &writeToken))
      goto done;

   VIOGPU_ESCAPE lease = {.Type = VIOGPU_BLT_BAR_LEASE, .DataLength = sizeof(lease.BltBarLease)};
   lease.BltBarLease.LookupCookie = slot->alias.Base.LookupCookie;
   lease.BltBarLease.Allocation = slot->allocation;
   lease.BltBarLease.Serial = ++slot->serial;
   lease.BltBarLease.CompletionEvent = VioGpuUmHandle(slot->reusable);
   lease.BltBarLease.Width = desc->Width;
   lease.BltBarLease.Height = desc->Height;
   lease.BltBarLease.WriteToken = writeToken;
   const BOOL traceLease = vgpuPresentTraceEnabled();
   LARGE_INTEGER leaseStart, leaseEnd;
   if (traceLease)
      QueryPerformanceCounter(&leaseStart);
   const HRESULT leaseHr = tritonKmEscape(&dev->Km, &lease);
   if (traceLease) {
      QueryPerformanceCounter(&leaseEnd);
      vgpuPresentTrace(L"Blt11 lease size=%ux%u ticks=%lld hr=0x%08lx", desc->Width, desc->Height,
                       leaseEnd.QuadPart - leaseStart.QuadPart, (unsigned long)leaseHr);
   }
   if (SUCCEEDED(leaseHr)) {
      result = slot->allocation;
      if (rgb10 && vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"Blt11 RGB10 GPU size=%ux%u", desc->Width, desc->Height);
      if (vgpuPresentTraceEnabled())
         vgpuPresentTrace(L"BAR D3D11 frame allocation=0x%x size=%ux%u capacity=%ux%u serial=%llu fmt=%u vk=%u",
                          result, desc->Width, desc->Height, slot->width, slot->height, slot->serial, desc->Format, image_info.format);
   }
done:
   if (surface) surface->lpVtbl->Release(surface);
   if (interop) interop->lpVtbl->Release(interop);
   return result;
}

D3DKMT_HANDLE
vgpuBltSource(PTRITON_DEVICE pD, PTRITON_RESOURCE src)
{
   /* the companion holds the resolved / single-subresource copy of the frame */
   ID3D11Resource *copy_src = src->pPresentCompanion ? src->pPresentCompanion : src->pResource;
   if (!copy_src || !pD->pDev1 || !pD->pCtx1 || !pD->KTCallbacks.pfnAllocateCb ||
       !pD->KTCallbacks.pfnLockCb || !pD->KTCallbacks.pfnUnlockCb)
      return 0;

   D3D11_TEXTURE2D_DESC d;
   ID3D11Texture2D_GetDesc((ID3D11Texture2D *)copy_src, &d);
   const BOOL timing = vgpuPresentTraceEnabled();
   LARGE_INTEGER start, end;
   WCHAR mode[2];
   const BOOL staging = timing && GetEnvironmentVariableW(L"VGPU_BLT_FORCE_STAGING", mode, 2) == 1 && mode[0] == L'1';
   if (timing)
      QueryPerformanceCounter(&start);
   const D3DKMT_HANDLE liveBar = staging ? 0 : vgpu_d3d11_bar_blt(pD, copy_src, &d);
   if (timing && liveBar) {
      QueryPerformanceCounter(&end);
      vgpuPresentTrace(L"Blt11 BAR total=%lld", end.QuadPart - start.QuadPart);
   }
   if (liveBar)
      return liveBar;

   const bool swizzle = vgpu_is_rgba8(d.Format);
   const bool rgb10 = d.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
   if (d.SampleDesc.Count != 1 || (!rgb10 && !swizzle && !vgpu_is_bgra8(d.Format))) {
      static LONG n;
      if (InterlockedIncrement(&n) <= 3)
         TR_LOG("vgpu: blt source: unsupported fmt=%u samples=%u", (UINT)d.Format, d.SampleDesc.Count);
      return 0;
   }

   if (src->vgpuCoherentW != d.Width || src->vgpuCoherentH != d.Height || !src->hVgpuCoherent[0]) {
      vgpuBltSourceRelease(pD, src);

      for (UINT k = 0; k < VGPU_BLT_SOURCE_RING; k++) {
         src->hVgpuCoherent[k] = vgpu_blt_coherent_alloc(pD, d.Width, d.Height);
         if (!src->hVgpuCoherent[k]) {
            vgpuBltSourceRelease(pD, src);
            return 0;
         }
      }
      D3D11_TEXTURE2D_DESC sd = d;
      sd.MipLevels = 1;
      sd.ArraySize = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      sd.MiscFlags = 0;
      if (FAILED(ID3D11Device1_CreateTexture2D(pD->pDev1, &sd, NULL, &src->pVgpuStaging))) {
         vgpuBltSourceRelease(pD, src);
         return 0;
      }
      src->vgpuCoherentW = d.Width;
      src->vgpuCoherentH = d.Height;
   }

   LARGE_INTEGER bt[5];
   QueryPerformanceCounter(&bt[0]);
   ID3D11Resource *readback = (ID3D11Resource *)src->pVgpuStaging;
   ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, readback, 0, 0, 0, 0, copy_src, 0, NULL);
   D3D11_MAPPED_SUBRESOURCE m;
   if (FAILED(ID3D11DeviceContext1_Map(pD->pCtx1, readback, 0,
                                       D3D11_MAP_READ, 0, &m)))
      return 0;
   QueryPerformanceCounter(&bt[1]);

   /* An earlier present packet can still own its coherent source. */
   const D3DKMT_HANDLE coherent = src->hVgpuCoherent[src->vgpuCoherentNext];
   src->vgpuCoherentNext = (src->vgpuCoherentNext + 1) % VGPU_BLT_SOURCE_RING;
   D3DDDICB_LOCK lock;
   memset(&lock, 0, sizeof(lock));
   lock.hAllocation = coherent;
   lock.Flags.WriteOnly = 1;
   HRESULT hr = pD->KTCallbacks.pfnLockCb(pD->hRTDevice.handle, &lock);
   QueryPerformanceCounter(&bt[2]);
   bt[3] = bt[2];
   D3DKMT_HANDLE ret = 0;
   if (FAILED(hr) || !lock.pData) {
      static LONG n;
      if (InterlockedIncrement(&n) <= 5)
         TR_LOG("vgpu: blt source: Lock(0x%x) failed 0x%08lx", coherent, hr);
   }
   if (SUCCEEDED(hr) && lock.pData) {
      if (vgpu_tearcheck_enabled())
         vgpu_tearcheck((const uint8_t *)m.pData, m.RowPitch, (LONG)d.Width, (LONG)d.Height, d.Format);
      const UINT row = d.Width * 4;
      for (UINT y = 0; y < d.Height; y++) {
         const uint8_t *s = (const uint8_t *)m.pData + (SIZE_T)y * m.RowPitch;
         uint8_t *t = (uint8_t *)lock.pData + (SIZE_T)y * row;
         if (rgb10) {
            vgpu_r10g10b10a2_to_bgra8(t, s, d.Width);
         } else if (!swizzle) {
            memcpy(t, s, row);
         } else {
            vgpu_rgba_to_bgra(t, s, d.Width);
         }
      }
      {
         static LONG n;
         if (d.Width >= 2000 && InterlockedIncrement(&n) <= 6) {
            const uint32_t *c = (const uint32_t *)((const uint8_t *)m.pData +
                                                   (SIZE_T)(d.Height / 2) * m.RowPitch) + d.Width / 2;
            const uint32_t *c0 = (const uint32_t *)m.pData;
            TR_LOG("vgpu: blt source %ux%u fmt=%u center=0x%08x corner=0x%08x alloc=0x%x",
                   d.Width, d.Height, (UINT)d.Format, *c, *c0, coherent);
         }
      }
      QueryPerformanceCounter(&bt[3]);
      D3DDDICB_UNLOCK unlock;
      memset(&unlock, 0, sizeof(unlock));
      unlock.NumAllocations = 1;
      unlock.phAllocations = &coherent;
      pD->KTCallbacks.pfnUnlockCb(pD->hRTDevice.handle, &unlock);
      ret = coherent;
   } else {
      static LONG n;
      if (InterlockedIncrement(&n) <= 3)
         TR_LOG("vgpu: blt source: lock failed 0x%08lx", hr);
   }
   ID3D11DeviceContext1_Unmap(pD->pCtx1, (ID3D11Resource *)readback, 0);
   QueryPerformanceCounter(&bt[4]);
   vgpu_blt_stats(d.Width, d.Height, bt);
   if (ret && vgpuPresentTraceEnabled())
      vgpuPresentTrace(L"Blt11 staging size=%ux%u copy_map=%lld lock=%lld cpu_copy=%lld unlock_unmap=%lld",
                       d.Width, d.Height, bt[1].QuadPart - bt[0].QuadPart, bt[2].QuadPart - bt[1].QuadPart,
                       bt[3].QuadPart - bt[2].QuadPart, bt[4].QuadPart - bt[3].QuadPart);
   return ret;
}

/* ---- format tables (from npt_shared_texture.c) --------------------------- */

uint32_t
npt_shared_texture_host_format(uint32_t dxgi_format)
{
   switch (dxgi_format) {
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
   default:
      return dxgi_format;
   }
}

uint32_t
npt_shared_texture_virgl_format(uint32_t dxgi_format)
{
   switch (dxgi_format) {
   case DXGI_FORMAT_B8G8R8A8_UNORM: return VIRGL_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_B8G8R8X8_UNORM: return VIRGL_FORMAT_B8G8R8X8_UNORM;
   case DXGI_FORMAT_R8G8B8A8_UNORM: return VIRGL_FORMAT_R8G8B8A8_UNORM;
   default:
      TR_LOG("vgpu: shared texture: unmapped DXGI format %u, assuming BGRA8", dxgi_format);
      return VIRGL_FORMAT_B8G8R8A8_UNORM;
   }
}

uint32_t
npt_shared_texture_virgl_copy_format(uint32_t dxgi_format)
{
   switch (dxgi_format) {
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      return VIRGL_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_B8G8R8X8_UNORM:
   case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8X8_TYPELESS:
      return VIRGL_FORMAT_B8G8R8X8_UNORM;
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      return VIRGL_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_R10G10B10A2_UNORM:
   case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      return VIRGL_FORMAT_R10G10B10A2_UNORM;
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      return VIRGL_FORMAT_R16G16B16A16_FLOAT;
   case DXGI_FORMAT_B5G6R5_UNORM:   return VIRGL_FORMAT_B5G6R5_UNORM;
   case DXGI_FORMAT_B5G5R5A1_UNORM: return VIRGL_FORMAT_B5G5R5A1_UNORM;
   case DXGI_FORMAT_B4G4R4A4_UNORM: return VIRGL_FORMAT_B4G4R4A4_UNORM;
   default:                         return 0;
   }
}
