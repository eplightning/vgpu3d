# D3D11 flip buffers on NVIDIA

DXGI marks composed flip buffers shared and displayable even when the application only requests render-target usage. Muck and the Vulkan WSI upload swapchain both reached the DDI with misc flags 0x20002. The DDI cannot establish explicit application intent from these flags.

Venus records when its Win32 WSI creates the upload-only D3D11 device. Triton queries this during synchronous device creation along with the original renderer driver ID. The decision stays on the device across buffer creation and resize. NVIDIA proprietary hosts first try direct tiled sharing for eligible shared flip buffers. A private render target handles the linear fallback. When a layer intercepts vkQueueSubmit, Triton queries the underlying driver with VK_KHR_maintenance7 through the loader. Only the WSI thread flag is read directly from Venus in that case, since a layer can wrap queue handles. An unidentified renderer keeps direct presentation. Legacy blits and scanout retain their existing policies.

On fallback, the private target is optimal-tiled. The original linear allocation stays registered for DWM and receives the GPU copy before the normal presentation relay. Check the per-process Flip11 device and Blt11 prepare events. Vulkan WSI should have wsiUpload=1 and companion=0. Direct NVIDIA flip targets should have nv14=1 on creation and import, and companion=0 on present. The linear fallback has companion=1 and shared=1. Scanout11 reports the separate primary path.

## Shared access with Vulkan layers

The module containing vkQueueSubmit can be a layer. Resolving a private Venus import there fails before the first present and makes the D3D11 shared-order path report device removal. With layers, the private import goes through vkImportSemaphoreWin32HandleKHR so the ICD receives the underlying handles. Only the synchronous call for the specified NT handle on that thread uses the private bridge. Direct submissions retain the original queue-based import.

## NVIDIA modifier capabilities

On an RTX 4090 with NVIDIA 620.73.04 and the unmodified .2536 Windows Venus ICD, six non-linear DRM modifiers passed the query and layout recreation checks. Each ID from `0x0300000000606010` through `0x0300000000606015` passed for BGRA8 and RGBA8 UNORM (also with mutable UNORM/sRGB view lists) and A2B10G10R10 UNORM. Each reports one plane, export and import support, and dedicated allocations only. All 60 explicit recreations passed. Offset was zero and row pitch was 7,680 bytes at 1920×1080 and 15,360 at 3840×2160.

| Modifier suffix | 1080p bytes | 4K bytes |
| --- | ---: | ---: |
| 10 | 8,294,400 | 33,177,600 |
| 11 | 8,355,840 | 33,177,600 |
| 12, 13 | 8,355,840 | 33,423,360 |
| 14 | 8,847,360 | 33,423,360 |
| 15 | 9,830,400 | 35,389,440 |

The linear modifier lacks COLOR_ATTACHMENT (0x80) even though the combined external image query returns success. Check both the modifier feature bits and the external image query. The probe uses the Windows KMT to renderer dma-buf translation. It creates unbound images and reconstructs the exact layout, without transferring memory between contexts. Validate dedicated export, import into a second context and rendered pixels before changing the NVIDIA gate. Keep the existing companion as fallback and leave Mesa unchanged.

## Muck stream-output diagnostic (.2539)

The 408 messages in the earlier flip capture are consistent with transient shader combinations. In the windowed bitblt diagnostic run, Muck created one stream-output-only declaration through tritonCreateGSWithSO_11 (no shader bytecode, stream 0, output slot 0, registers 0/1/2 with masks 0x7/0x7/0xf, one 40-byte stride, rasterized stream 0xffffffff).

The first 48 detailed binds alternated between two states:

- tritonGsSetShader bound GS 66 with VS 65 and a stream-output target. The three outputs matched, and DXVK creation succeeded.
- After unbinding the target, tritonVsSetShader selected VS 7, which only outputs SV_Position. Triton tried to rebuild GS 66 against that signature before Unity unbound the GS. tritonFillSoDecl could not match registers 1 and 2. DXVK was never called for that pair. The logged E_INVALIDARG came from the local initial value in tritonBindSoOnlyGS.

The full device counters recorded 5,990 binds, 2,995 mismatches and 14,975 draws with the stream-output-only GS selected. Zero draws lacked the generated shader. Muck exited normally and .2536 was restored. This checks binding availability, not the contents of the output buffer. Treat the repeated diagnostics as unnecessary bind-time work. If optimizing, defer resolving changed shader combinations until a draw and retain the last valid generated shader for reuse with its matching source. Preserve errors for a mismatch actually consumed by a draw.

The driver now suppresses the temporary signature mismatch during binding and retains errors for actual shader creation. Reconstruction timing remains unchanged. See the [shared target audit and two-context probe](nvidia-shared-render-targets.md).
