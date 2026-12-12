/* SPDX-License-Identifier: MIT */
#pragma once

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
   HRESULT (STDMETHODCALLTYPE *GetVulkanResourceInfo1)(vgpu_vk_interop *, ID3D12Resource *, UINT64 *, UINT64 *, VkFormat *);
   HRESULT (STDMETHODCALLTYPE *CreateInteropCommandQueue)(vgpu_vk_interop *, const D3D12_COMMAND_QUEUE_DESC *, UINT32, ID3D12CommandQueue **);
   HRESULT (STDMETHODCALLTYPE *CreateInteropCommandAllocator)(vgpu_vk_interop *, D3D12_COMMAND_LIST_TYPE, UINT32, ID3D12CommandAllocator **);
   HRESULT (STDMETHODCALLTYPE *BeginVkCommandBufferInterop)(vgpu_vk_interop *, ID3D12CommandList *, VkCommandBuffer *);
   HRESULT (STDMETHODCALLTYPE *EndVkCommandBufferInterop)(vgpu_vk_interop *, ID3D12CommandList *);
} vgpu_vk_interop_vtbl;

struct vgpu_vk_interop {
   const vgpu_vk_interop_vtbl *lpVtbl;
};

struct vgpu_blt_convert_batch {
   vgpu_vk_interop *interop;
   VkCommandBuffer cmd;
   VkImage image;
   VkImageLayout layout;
   VkBuffer buffer;
   VkDeviceSize offset;
};

static BOOL
vgpu_begin_blt_conversion(ID3D12Device *dev, ID3D12GraphicsCommandList *list, ID3D12Resource *source,
                 ID3D12Resource *dest, struct vgpu_blt_convert *scratch, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *fp,
                 struct vgpu_blt_convert_batch *batch)
{
   static const GUID iid = {0x902d8115, 0x59eb, 0x4406, {0x95, 0x18, 0xfe, 0x00, 0xf9, 0x91, 0xee, 0x65}};
   vgpu_vk_interop *interop;
   if (ID3D12GraphicsCommandList_GetType(list) != D3D12_COMMAND_LIST_TYPE_DIRECT ||
       FAILED(ID3D12Device_QueryInterface(dev, &iid, (void **)&interop)))
      return FALSE;

   const vgpu_vk_interop_vtbl *vk = interop->lpVtbl;
   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice device;
   VkFormat format;
   UINT64 image, buffer, ignored, offset;
   if (FAILED(vk->GetVulkanResourceInfo1(interop, source, &image, &ignored, &format)) ||
       !image || (fp->Footprint.Format == DXGI_FORMAT_R10G10B10A2_UNORM ?
                  format != VK_FORMAT_A2B10G10R10_UNORM_PACK32 :
                  (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB)) ||
       FAILED(vk->GetVulkanResourceInfo(interop, dest, &buffer, &offset)) || !buffer ||
       FAILED(vk->GetVulkanHandles(interop, &instance, &physical, &device)) ||
       !vgpu_blt_convert_init(scratch, instance, physical, device,
                        fp->Footprint.Width, fp->Footprint.Height, format)) {
      vk->Release(interop);
      return FALSE;
   }
   vk->GetVulkanImageLayout(interop, source, D3D12_RESOURCE_STATE_PRESENT, &batch->layout);
   if (batch->layout == VK_IMAGE_LAYOUT_UNDEFINED ||
       FAILED(vk->BeginVkCommandBufferInterop(interop, (ID3D12CommandList *)list, &batch->cmd))) {
      vk->Release(interop);
      return FALSE;
   }
   batch->image = (VkImage)image;
   batch->buffer = (VkBuffer)buffer;
   batch->offset = offset + fp->Offset;
   batch->interop = interop;
   return TRUE;
}
