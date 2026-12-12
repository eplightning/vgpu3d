/* SPDX-License-Identifier: MIT */
#pragma once

/* Exported readbacks have TRANSFER_DST usage only. Convert in device-local
 * memory and keep the scratch image under the same retirement as the BAR slot. */
struct vgpu_blt_convert {
   VkDevice device;
   VkFormat sourceFormat;
   VkDeviceMemory memory;
   VkImage image;
   PFN_vkDestroyImage destroy;
   PFN_vkFreeMemory free_memory;
   PFN_vkCmdPipelineBarrier barrier;
   PFN_vkCmdBlitImage blit;
   PFN_vkCmdCopyImageToBuffer copy;
};

static inline BOOL
vgpu_rgb10_enabled(void)
{
   WCHAR value[2];
   return GetEnvironmentVariableW(L"VGPU_BLT_RGB10", value, 2) != 1 || value[0] != L'0';
}

static inline void
vgpu_blt_convert_destroy(struct vgpu_blt_convert *rgb)
{
   if (rgb->image)
      rgb->destroy(rgb->device, rgb->image, NULL);
   if (rgb->memory)
      rgb->free_memory(rgb->device, rgb->memory, NULL);
   *rgb = (struct vgpu_blt_convert){0};
}

static inline BOOL
vgpu_blt_convert_init(struct vgpu_blt_convert *rgb, VkInstance instance, VkPhysicalDevice physical,
                VkDevice device, UINT width, UINT height, VkFormat sourceFormat)
{
   if (rgb->image) {
      if (rgb->device != device)
         return FALSE;
      if (rgb->sourceFormat == sourceFormat)
         return TRUE;
      vgpu_blt_convert_destroy(rgb);
   }

   /* An sRGB blit decodes the source. Encode again to preserve the stored bytes. */
   const VkFormat destFormat = sourceFormat == VK_FORMAT_R8G8B8A8_SRGB ?
                               VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;

   HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
   PFN_vkGetInstanceProcAddr gipa = loader ? (void *)GetProcAddress(loader, "vkGetInstanceProcAddr") : NULL;
   if (!gipa)
      return FALSE;
   PFN_vkGetDeviceProcAddr gdpa = (void *)gipa(instance, "vkGetDeviceProcAddr");
   PFN_vkGetPhysicalDeviceMemoryProperties memory = (void *)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
   PFN_vkGetPhysicalDeviceFormatProperties format = (void *)gipa(instance, "vkGetPhysicalDeviceFormatProperties");
   if (!gdpa || !memory || !format)
      return FALSE;
   VkFormatProperties src, dst;
   format(physical, sourceFormat, &src);
   format(physical, destFormat, &dst);
   if (!(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
       !(dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
      return FALSE;

   PFN_vkCreateImage create = (void *)gdpa(device, "vkCreateImage");
   PFN_vkGetImageMemoryRequirements requirements = (void *)gdpa(device, "vkGetImageMemoryRequirements");
   PFN_vkAllocateMemory allocate = (void *)gdpa(device, "vkAllocateMemory");
   PFN_vkBindImageMemory bind = (void *)gdpa(device, "vkBindImageMemory");
   rgb->device = device;
   rgb->sourceFormat = sourceFormat;
   rgb->destroy = (void *)gdpa(device, "vkDestroyImage");
   rgb->free_memory = (void *)gdpa(device, "vkFreeMemory");
   rgb->barrier = (void *)gdpa(device, "vkCmdPipelineBarrier");
   rgb->blit = (void *)gdpa(device, "vkCmdBlitImage");
   rgb->copy = (void *)gdpa(device, "vkCmdCopyImageToBuffer");
   if (!create || !requirements || !allocate || !bind || !rgb->destroy ||
       !rgb->free_memory || !rgb->barrier || !rgb->blit || !rgb->copy)
      return FALSE;

   const VkImageCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = destFormat, .extent = {width, height, 1},
      .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
   };
   VkImage image;
   if (create(device, &info, NULL, &image) != VK_SUCCESS)
      return FALSE;
   rgb->image = image;
   VkMemoryRequirements req;
   VkPhysicalDeviceMemoryProperties props;
   requirements(device, image, &req);
   memory(physical, &props);
   for (UINT i = 0; i < props.memoryTypeCount; ++i) {
      if (!(req.memoryTypeBits & (1u << i)) || !(props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
         continue;
      const VkMemoryAllocateInfo alloc = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = i,
      };
      VkDeviceMemory mem;
      if (allocate(device, &alloc, NULL, &mem) != VK_SUCCESS)
         break;
      rgb->memory = mem;
      if (bind(device, image, mem, 0) == VK_SUCCESS)
         return TRUE;
      break;
   }
   vgpu_blt_convert_destroy(rgb);
   return FALSE;
}

static inline void
vgpu_blt_convert_record(const struct vgpu_blt_convert *rgb, VkCommandBuffer cmd, VkImage source, VkImageLayout layout,
                  VkBuffer buffer, VkDeviceSize offset, UINT pitch, UINT width, UINT height)
{
   VkImageMemoryBarrier images[2] = {{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      .oldLayout = layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = source, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   }};
   images[1] = images[0];
   images[1].image = rgb->image;
   images[1].srcAccessMask = 0;
   images[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   images[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   images[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   rgb->barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, NULL, 0, NULL, 2, images);
   const VkImageBlit region = {
      .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets[1] = {width, height, 1},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets[1] = {width, height, 1},
   };
   rgb->blit(cmd, source, images[0].newLayout, rgb->image, images[1].newLayout, 1, &region, VK_FILTER_NEAREST);
   images[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   images[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   images[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   images[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
   rgb->barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, NULL, 0, NULL, 1, &images[1]);
   const VkBufferImageCopy copy = {
      .bufferOffset = offset, .bufferRowLength = pitch / 4,
      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, height, 1},
   };
   rgb->copy(cmd, rgb->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
   images[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   images[0].newLayout = layout;
   images[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
   images[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
   const VkMemoryBarrier host = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
   };
   rgb->barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                0, 1, &host, 0, NULL, 1, images);
}
