/* SPDX-License-Identifier: MIT */
#pragma once

#include <windows.h>
#include <vulkan/vulkan_core.h>

HMODULE vgpuDeviceModule(VkInstance instance, VkDevice device);
HMODULE vgpuVkd3dModule(void);
