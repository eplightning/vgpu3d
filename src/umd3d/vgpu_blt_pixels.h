/* SPDX-License-Identifier: MIT */
#ifndef VGPU_BLT_PIXELS_H
#define VGPU_BLT_PIXELS_H

#include <stdint.h>
#include <string.h>

static inline uint32_t vgpu_unorm10_to_unorm8(uint32_t value)
{
   return (value * 255u + 511u) / 1023u;
}

static inline void vgpu_r10g10b10a2_to_bgra8(uint8_t *dst, const uint8_t *src, uint32_t width)
{
   for (uint32_t x = 0; x < width; ++x) {
      uint32_t pixel;
      memcpy(&pixel, src, sizeof(pixel));
      dst[0] = (uint8_t)vgpu_unorm10_to_unorm8((pixel >> 20) & 1023u);
      dst[1] = (uint8_t)vgpu_unorm10_to_unorm8((pixel >> 10) & 1023u);
      dst[2] = (uint8_t)vgpu_unorm10_to_unorm8(pixel & 1023u);
      dst[3] = (uint8_t)((pixel >> 30) * 85u);
      src += sizeof(pixel);
      dst += sizeof(pixel);
   }
}


static inline void
vgpu_rgba_to_bgra(uint8_t *dst, const uint8_t *src, unsigned width)
{
   const uint32_t *in = (const uint32_t *)src;
   uint32_t *out = (uint32_t *)dst;
   for (unsigned x = 0; x < width; ++x) {
      const uint32_t p = in[x];
      out[x] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
   }
}

#endif
