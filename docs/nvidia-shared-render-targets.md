# NVIDIA shared render targets

## Scope

The RTX 4090 with NVIDIA 620.73.04 reports no COLOR_ATTACHMENT bit for DRM_FORMAT_MOD_LINEAR on the surveyed BGRA8, RGBA8, sRGB view formats and A2B10G10R10. The external image query alone succeeded. Both checks matter. Avoid requesting attachment usage on that layout even if the application usually just copies. This finding concerns Vulkan DRM modifier images on this driver. It does not establish the features of other formats, drivers or ordinary Vulkan linear tiling.

Windows Venus translates eligible external images without explicit modifier information to the linear DRM modifier in vn_image.c. See the corresponding query in vn_physical_device.c. A caller requesting optimal tiling can therefore end up with a linear external image. The vkd3d KMT patch chooses the handle type. The linear texture patch also assumes that layout on reopen.

## Validated configuration in .2545

Eligible NVIDIA shared render targets use the single-plane NV14 layout by default. D3D11 flip buffers can fall back to a private target and a present copy. Offscreen D3D11 typeless or RTV/UAV textures that cannot use the required views use a linear transfer companion with private rendering in each process. D3D12 broad producer sharing remains opt-in. Mesa hosts retain the previous linear policy.

## Source audit before modifier integration

These are possible uses from code inspection. A render-capable descriptor alone cannot tell us which operations a particular application executes.

| Path | Exposure and required change |
| --- | --- |
| D3D11 displayable flip targets | tritonResource.c protects the NVIDIA flip case with private rendering and a shared companion. Prefer a validated tiled shared target for direct rendering. Retain private rendering on failure and check the fallback companion's usage. |
| Other D3D11 shared textures | tritonResource.c and the DXVK shared-handle patch allow renderable legacy, NT and keyed textures outside the flip gate. Both creator and opener can draw or clear. Include non-present composition and capture targets when renderable. Query R8 separately for A8 emulation. |
| D3D11 present-only companions | tritonResourceSyncPresentCompanion copies or resolves to the shared destination, whose descriptor includes render-target binding. Check whether the resolve or format conversion renders. Reduce usage on transfer-only images or move both ends together. |
| D3D12, D3D9On12 and 11On12 | tritonResource12.c creates direct shared backing for primary targets, the optional broad sharing probe and a fallback when companion creation fails. All can expose a shared render target. Normal private rendering with a companion still needs its copy or resolve destination checked in tritonPresent12.c. |
| WPF D3DImage and same-process late sharing | t12OpenCompanion can promote the shared companion into the owner's actual resource. Future writes by either device can then render to it. Late sharing currently tests for linear metadata. Update promotion and both aliases together. |
| Cross-API imports | vgpuOpenSharedTexture12 uses vkd3d_vgpu_open_linear_texture. tritonSharedBridgeOpenRes can reopen through DXVK. Both must recreate the producer's exact layout before allowing attachment use, including shared video-processing outputs. Sampling NV12 alone does not imply attachment use. |
| Scanout | D3D11 blob scanout normally copies private rendering into a linear primary. Audit fallback on private allocation failure and blob-direct, which can render directly. Keep the final scanout surface compatible with the host's pitch contract. Use an intermediate if necessary. |
| Other external Vulkan images | Check the same Venus translation for any caller requesting an external color attachment. Direct Vulkan consumers do not automatically use Triton's shared metadata. |

The Vulkan WSI D3D11 upload path in wsi_common_win32.cpp uses UpdateSubresource. Preserve its zero companion copies. Check image usage separately. Pooled BAR and coherent readback buffers are buffers and cannot be color attachments.

## Import contract

In src/umd3d/vgpu_triton_backend.c, tritonSharedBridgeExportBlob uses the modifier member for a Windows handle. Keep this separate from the real DRM modifier. Version the metadata and preserve the selected modifier, plane count, offsets, row pitches, allocation size, format and compatible views, image flags and usage. Validate requirements on reopen. Never reinterpret a tiled allocation as linear on import failure or forward a Windows token as a DRM modifier. Choose fallback before sharing. Keep Mesa host policy unchanged.

## Standalone validation

Build with `python tests/probe/modifier-share/build.py`. Run Run.cmd from the resulting vgpu-modifier-share directory on Windows. The private test DLL exposes modifier queries locally. It does not register an ICD. The test offers all six single-plane NVIDIA layouts to the exporter, queries the selected layout, and reconstructs it explicitly in a second Venus context via a dedicated KMT allocation. The producer completes before the consumer acquires the image. Raw copies and sampled output are checked for every pixel through the resize cycle. This isolates layout compatibility from asynchronous presentation.

Record modifier-share.txt selections for 1601×901, 3839×2159 and the return to 1601×901 for all five view cases before changing presentation. The Linux software control passed 15/15 using optimal images and opaque fds. It cannot establish an NVIDIA modifier choice or KMT interoperability.

### Initial two-context run

All 15 NVIDIA cases selected `0x0300000000606014`. Both contexts reported offset zero and the same size and pitch on every recreation.

| Dimensions | Row pitch | Allocation bytes |
| --- | ---: | ---: |
| 1601×901 | 6,464 | 6,619,136 |
| 3839×2159 | 15,360 | 33,423,360 |

The first verifier reported 6/15. Raw RGB10A2 was exact. Its sampled RGBA8 mismatches had the same counts and first failing coordinates as the BGRA8 and RGBA8 raw conversions. Both sRGB cases passed throughout. The first mismatch converted 323/1023 to 80/255 where the CPU expected 81/255. The original capture lacks the full error distribution. The revised verifier allows one code of conversion error relative to the CPU and requires identical raw and sampled pixels across contexts. Its local control passed 15/15 and a single flipped importer bit per case failed 15/15.

### Verified two-context run and .2540

The revised Windows run passed 15/15 with zero raw or sampled differences between contexts. No CPU conversion differed by more than one code. Every size and format chose 0x0300000000606014.

The .2540 candidate limits the direct path to the existing NVIDIA D3D11 shared flip gate. The private Venus scope covers a matching synchronous external texture creation. The exporter requests only the measured modifier after checking the format, view features, usage and external capabilities. The NV14 layout tag identifies this one modifier and plane topology. Plane zero carries the host offset and pitch. The KMT token retains its previous field. DWM's DXVK reopen and expired-handle retry request explicit reconstruction. A tagged import fails if that layout cannot be used. An unsupported producer retains the private rendering and linear companion route. Scanout, WSI upload, D3D12 and ordinary offscreen sharing remain outside this change.

Verify Flip11 create nv14=1 and Flip11 import nv14=1 with a successful HRESULT and companion=0 for the corresponding Blt11 events. Pixel checks alone cannot distinguish fallback from direct rendering.

### .2540 Windows integration

The 120-second 3840×1960 at 120 Hz capture recorded 15 NV14 creates and 13 DWM imports, all successful. Imports are on demand. Two Muck creates have no corresponding observed import. The trace has no resource IDs for one-to-one matching.

| Producer | NV14 creates | DWM NV14 imports by size | Flip prepares | Companion copies |
| --- | ---: | ---: | ---: | ---: |
| D3D11 tearcheck x64 and x86 | 3 + 3 | 6 at 1574×829 | 6,872 + 483 | 0 |
| Muck | 6 | 4 at 3840×1960 | 3,002 | 0 |
| Windows Terminal | 3 | 3 at 2282×1110 | 126 | 0 |
| Vulkan tearcheck | 0 | — | 2,235 | 0 |
| GravityMark Vulkan | 0 | — | 6,383 | 0 |

D3D11 x64, x86 and Vulkan showed both colors with zero mixed or unexpected captures across 242 samples. Both Vulkan devices reported wsiUpload=1. PresentMon counted 1,910 displayed Muck presents and 2,793 displayed GravityMark presents. Median time in Present was 0.0885 and 0.1026 ms respectively. This run verified routing and automated pixels, without a matched performance comparison or a forced fallback.

### FP16, live resize and late sharing

The .2540 FP16 test found six usable modifiers. The dedicated two-context test with modifier 0x0300000000606014 passed all three sizes. The companion fallback displayed 40 correct frames. In the RGBA8 drag, three early growth frames showed mixed desktop samples when the sample grid extended beyond the previous client area inside WM_SIZE. Posting the check back to the message loop let the window transaction finish.

On .2541, all 100 RGBA8 resizes (64 during live drag) and 36 FP16 resizes passed, including deterministic replay of the three growth sizes. All 414 tagged imports succeeded. Counts, dimensions and pitches matched three buffers per creation, with 64-byte pitch alignment at four and eight bytes per pixel respectively. All 45 FP16 presents used zero companion copies.

The .2542 candidate distinguishes direct NV14 shares from NV14 companions requiring same-process promotion. An opener must agree with the creator's recorded layout. The existing vkd3d import validates the plane and backing size. Venus applies the explicit modifier during image creation. The ordinary late-share gate remains limited to eligible BGRA and BGRX companions. Direct D3D9On12 and D3D12 producer matrix coverage uses the existing process-local broad probe, still off by default. Run check/Run-NvidiaSharing.cmd on the Windows desktop and collect the entire vgpu-nvshare folder. Inspect layout evidence separately from pixel pass counts. Mesa continues using the previous layout.

### .2542 WPF and matrix

All six WPF D3DImage positive cases displayed the expected colors with a tiled promotion (private, shared, D3D11 on x86 and x64). The two plain controls passed. The two disabled controls rejected promotion as intended. All 99 recorded imports of the 160×120 NV14 companion succeeded.

The matrix passed 72/72 for pixels and synchronization. The initial route summary matched unrelated 32×32 BGRX back buffers on the D3D9 device. Reclassifying by test texture extent and format gives 4 direct NV14 cases (BGRA and BGRX), 52 linear cases, 14 without a D3D12 route observation and 2 stock BLT controls. The 32×32 and 37×37 RGBA8 shares were linear where observed. Do not equate a green matrix with tiled coverage. The vkd3d RGBA8 view list includes UINT and SINT alongside UNORM and sRGB. Run Check-VenusModifiers.exe --views with the .2542 release Venus DLL to compare the exact selector and individual view features before changing view support.

### Typed RGBA8 view selection

On .2542 the selector chose NV14 for all 15 control combinations and linear for all 12 combinations containing UINT or SINT at 32, 37 and 256 pixels square. The joint external image queries succeeded in every case. NVIDIA listed seven modifiers for UNORM, sRGB and R8, and none for RGBA8 UINT, SINT, SNORM or native A8.

The .2543 candidate keeps the full compatibility list and checks the base format and complete image query. For an RGBA8 UNORM base, advertised UINT and SINT casts are checked at actual view creation. An unsupported integer view fails locally. This does not implement integer reinterpretation. See the [Vulkan image view format features](https://docs.vulkan.org/spec/latest/chapters/resources.html#resources-image-view-format-features).

D3D11 shared typed render targets without CPU or unordered access can request NV14 outside the flip path. This includes A8 when backed by R8. The matrix matches the test extent and format. Check the separate layout totals and the individual create/import records. The WPF, alias, alpha, keyed and fence runs are grouped under one output directory. Primary scanout still requires its own linear pitch contract.

### .2543 Windows validation

The x64 and x86 run passed 72/72 matrix cases. All 70 sharing cases recorded NV14 for the test texture and the other two were stock BLT controls. The RGBA8 imports included 32×32 at pitch 128 and 37×37 at pitch 192. No tagged import failed. The matrix enables the experimental D3D12 producer policy for the cases that need it. Ordinary D3D12 and D3D9On12 creation retains its existing policy.

WPF passed all ten expectations. Six D3DImage cases covering private, shared and D3D11 content promoted a tiled companion. All 98 recorded 160×120 companion imports succeeded. Both plain controls displayed and both disabled controls rejected promotion.

All twelve additional D3D11 runs passed. BGRA, A8 (including MSAA resolve), keyed clear, copy, draw and shared fence cases recorded tiled creates. The two keyed dispatch tests exercise unordered access and passed without a tiled create. They cover synchronization only. No unsupported integer view was observed.

These results cover the NVIDIA metadata paths. CPU-accessible and UAV resources, primary scanout and external callers without this layout contract retain their existing policies. Mesa hosts remain untested and use the prior linear path.

### .2544 Windows validation

The matrix passed 72/72 with 70 NV14 sharing cases and two stock BLT controls. WPF passed all ten expectations. All 16 D3D11 checks passed.

The keyed dispatch, mixed RTV/UAV and typeless RGBA8 tests each ran x64 to x86 and x86 to x64. All six recorded a private render texture in both processes and a linear transfer companion. Both processes created the UNORM RTV and UINT UAV on the typeless resource. Pixel readback passed in both directions after the keyed handoffs. The mixed test used a draw on the producer and a compute dispatch on the consumer.

The base modifier's storage feature alone does not establish support for the whole image and view list. These runs validate the companion path for those combinations. They do not identify which capability check rejected direct sharing or measure the extra GPU copies.

### Typed storage selection in .2545

Four .2544 companion cases used R8G8B8A8_UNORM (28), two used R8G8B8A8_TYPELESS (27) and none used BGRA. DXVK lists the paired sRGB format for both typed RGBA8 and BGRA8. The recorded NV14 features were 0x1dd83 for both UNORM formats and 0x1dd81 for both sRGB formats. Requiring storage on the sRGB entry rejected both typed families.

The selector now requires storage on the typed UNORM base and checks the paired sRGB entry for the remaining features. The full external image query retains storage usage and the view list. Typeless selection remains strict. A local replay of the format checks with the captured masks reproduced both typed rejections on .2544 and accepted both on .2545. Removing base storage support or supplying an incomplete typeless list still failed. The replay excludes driver image creation and cross-process pixel checks.

Run-NvidiaSharing requires NV14 for typed RGBA8 dispatch and mixed RTV/UAV, and for the BGRA8 mixed case when D3D11 advertises typed UAV support. The typeless RGBA8 case expects a companion on this host.

### .2545 Windows validation

Both x64 and x86 passed. All four RGBA8 UNORM cases (dispatch and mixed draw/dispatch in each direction) and both BGRA8 UNORM mixed cases recorded NV14 at bind flags 0xa8. Neither BGRA case was skipped. The two typeless RGBA8 cases used transfer companions on both sides. All eight passed the keyed handoff and pixel checks.

All 18 D3D11 checks passed, along with 10 WPF expectations and 72 matrix cases (70 NV14 and two stock controls). The earlier .2541 live resize check and the .2545 sharing checks are separate captures.
