/* SPDX-License-Identifier: MIT */
#ifndef VGPU_FENCE_RELAY_H
#define VGPU_FENCE_RELAY_H

#include <windows.h>
#include <d3dkmthk.h>

struct vgpu_fence_signaler {
   D3DKMT_HANDLE adapter, device, fence;
   PFND3DKMT_CLOSEADAPTER close_adapter;
   PFND3DKMT_DESTROYDEVICE destroy_device;
   PFND3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy_sync;
   PFND3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal_cpu;
};

HRESULT vgpuFenceSignalerInit(struct vgpu_fence_signaler *signaler, LUID adapter_luid,
                             D3DKMT_HANDLE wait_fence, BOOL log);
HRESULT vgpuFenceSignalerPublish(struct vgpu_fence_signaler *signaler, UINT64 value);
void vgpuFenceSignalerDestroy(struct vgpu_fence_signaler *signaler);

#endif
