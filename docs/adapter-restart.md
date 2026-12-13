# Adapter restart and display timing checks

## Lifetime audit

Triton uses runtime callback handles for its WDDM device. The shared allocation bridge needs kernel handles for direct D3DKMT calls. Each TRITON_KM now lazily opens a separate helper on the adapter LUID returned by the KMD. D3D11 and D3D12 both use this for shared allocation work, including BAR aliases. The SRW lock protects replacement and reference acquisition. A detached helper closes only after its last caller has finished, including temporary alias destruction. A stale handle or removed device allows one retry. A missing LUID retains first-adapter selection. A known LUID must match.

A new device must recreate resources after loss. Retrying an invalid global handle does not make old content valid. Recovery can construct a temporary alias only when a refreshed lookup still indicates an expired handle and backing metadata is available.

* Both Triton capability probing and regular device creation select the DXVK adapter by LUID. The private DXGI factory refreshes its shared Vulkan instance if the requested LUID is absent. Existing factories retain their own references. A matching LUID alone cannot rule out all stale driver state.
* The remaining backend once-only state covers loader entry points, tracing and process detection. The D3D12 serializer and diagnostics do not own a KMT device. The framebuffer worker resets on device change or destruction and retains only the callback inputs it needs. Blob scanout bypasses it.
* Private CPU fence signalers belong to D3D11 devices and D3D12 queues. A replacement device creates new signalers. The D3D12 late-share list tracks live resources by cookie under a lock. It unlinks entries at destruction. Opening still requires valid backing on the consumer device.
* Venus owns the adapter, device and LUID on the Win32 renderer. Process-level synchronization bookkeeping and the mapping fault guard do not supply the adapter for new renderers.

## Recovery validation for 1.0.26335.2549

Copy this directory to a local Windows drive and run Run-Recovery.cmd normally. Save work first. Both operations interrupt the display. Approve elevation when prompted. The probes run as the desktop user.

1. Starting on an older release, the runner signs and updates the package in place while probes are open. It retains the old DriverStore package and enables two local DWM full dumps in %ProgramData%\VgpuDwmDumps. It skips the separate VRAM restart. The outgoing driver handles this removal.
2. Check taskbar, thumbnails, Peek, Mica and shadows before opening other applications. Type OK if healthy. Any other response records the problem and stops the run. The next stage restarts the display adapter once using .2549. Starting on .2549 skips the installation stage.
3. Repeat the visual check. Copy the complete Desktop vgpu-recovery-* directory, including trace files. Full dumps remain separate. To restore prior dump settings run Enable-DwmDumps.ps1 -Restore as administrator.

Each stage holds old devices across the switch in four processes. D3D11 probes require an old-device error and check new shared texture content on screen in both architectures. D3D12 probes log the old device status and require a fresh command queue to signal a fence in both architectures. A change of Explorer or DWM PID fails the survival check. No kernel stack session or SyncTiming override is required.

The Windows installer inside vgpu3d is a dependency. Launching it directly bypasses this test and its in-place upgrade policy.

The .2549 release excludes the Phase 0 QPC ring and timestamps. Define VIOGPU_PHASE_TIMING for a diagnostic kernel build to collect them. The D3D11 relay stops periodic retry on STATUS_DEVICE_REMOVED from its private signaler. Other signal failures retain the backstop. Control completions transfer response ownership before waking synchronous callers. An abandoned wait releases through its last reference. A cancelled request returns failure and retains queue ownership.

## Phase 0

Run Run-Phase0.cmd normally with the SPICE GL viewer visible. Approve PresentMon. Keep the entire vgpu-phase0-* folder. No SyncTiming override is needed. The escape subscribes at the current ring tail and recording expires two seconds after the last read. Reader gaps are logged.

Use motion.txt to trim the QPC series to active animation. Kind 1 records the QPC associated with the scanline vblank timestamp and its sequence. Kind 2 records successful scanout RESOURCE_FLUSH responses at guest dequeue, with the matching enqueue timestamp and resource ID. Queueing, kick batching and DPC scheduling contribute to the interval. Use the sequence and elapsed QPC for the vblank rate, and the same interval for DWM presents. Compare reply and submission intervals, response times and phase relative to the preceding vblank. A stable response interval alone cannot prove host synchronization. No frequency or phase correction is enabled.

## Removal drain

On .2546 two successful restarts held the System thread for 10.013 and 10.000 seconds inside CtrlQueue::AskDisplayInfo called from VioGpuAdapterClose in RemoveDevice. The desktop changed from 3840×1960 at 192 DPI to 1280×800 at 96 DPI during this wait, then recovered. Neither trace reproduced the persistent taskbar failure.

Starting with .2547 the removal drain also checks the control used ring directly. It retains the ordered GET_DISPLAY_INFO barrier and timeout for genuinely stalled host work. The outgoing driver handles removal, so measure a restart after installation. Run-Recreate.cmd now includes kernel switch stacks, Triton events and shell geometry under the trace subfolder. Requires xperf. The visual check is reported separately.

## Live package switch on .2548

DWM failed in CD3DDevice::OpenSharedTexture on the .2546 to .2547 update. Two complete driver generations were mapped. Venus layout overrides live in per-module TLS, so setting the override in the wrong module can break image import. The dump cannot establish which module received the override. Triton now uses the Vulkan device dispatch owner for these hooks and falls back to the exact package path when a layer wraps dispatch. The Venus module trace compares that choice with the old basename lookup.

From a working older installation run Install-Tracked.cmd as administrator from a local copy. This signs the test package, keeps DWM full dumps enabled, and requests an in-place update without removing old packages or restarting for VRAM detection. Keep the Desktop vgpu-install-* directory. Check the active version in summary.txt. Explorer and DWM PID changes are recorded in geometry.txt. A successful update tests both module selection and the gentler installer. It does not establish which one affected recovery.

### Validation on .2547 to .2548

The in-place update returned success in 4.86 s. DWM and Explorer kept their original PIDs. The first sample at 3840×1960 and 192 DPI followed the temporary 1280×800 and 96 DPI sample by 0.89 s. The active driver reported 120 Hz.

In the recorded Venus module events the old basename lookup disagreed with the Vulkan dispatch owner twice in DWM, four times in Explorer and twice in another process. All eight owners matched the package sibling. All 34 recorded Flip11 imports used the NVIDIA layout override and succeeded, including 30 in DWM. This confirms the module-selection bug during live updates. Its contribution to the earlier crash remains an inference.

Trace stop returned 0x80071068, so these counts cover only the available records. WER reported a same-minute LiveKernelEvent 1a8. The live dump needs separate analysis if available.

### Phase 0 result on .2548 at 120 Hz

The 18.006 s motion interval contained 2,160 DWM presents, zero reported DWM drops and 2,160 successful flush replies. Both the configured override and Windows mode were 120 Hz. Over this interval the KMD vblank sequence ran at 120.002 Hz and DWM presents at 120.005 Hz. DWM display-change intervals had a standard deviation of 0.285 ms and p99 of 8.951 ms. The full 26 s sample had contiguous indices and vblank sequences. A 21.164 ms interval followed by a 0.053 ms interval occurred before motion. The cumulative missed-deadline counter stayed at 1 throughout.

Flush reply intervals in ms were 7.817 / 8.315 / 8.839 at p01 / p50 / p99. Enqueue-to-dequeue time was 0.290 ms median, 0.557 ms p99, 2.018 ms maximum. The correlation between successive submission intervals and the corresponding reply intervals was 0.85.

Flip calls TryPromoteFlip before recording the vblank timestamp. Pair each flush with the first vblank after its enqueue to avoid wrapping near-zero phase errors into the next cycle. Each active flush paired with a distinct vblank. Reply minus vblank was +0.7 microseconds median and +0.526 ms p99. Linear fit yielded +0.019 ms drift in 18 seconds. Guest scheduling and response processing can explain this close alignment. No physical display timestamp was collected. The viewer field only specified 120.

Keep steering disabled. The discriminating control is a known mismatch, for example 119 Hz guest versus 120 Hz host with SPICE GL visible. Compare phase concentration of replies and submissions modulo the host period across the beat cycles. If replies follow guest submissions across the full host cycle, reject this signal.

### Phase 0 offset control and decision

On .2548 the guest reported 119 Hz while the viewer was reported as 120 Hz. The script restored the registry override to 120 after the first restart, before capture. The second restart restored the active mode to 120. During 18.015 s of motion the vblank rate was 119.000 Hz, DWM presented at 119.005 Hz with zero recorded drops, and flush submissions and replies both averaged 119.002 Hz. The 2,144 replies took 0.284 ms median and 0.555 ms p99. Display-change standard deviation was 0.289 ms.

For event times t in guest QPC seconds, phase concentration is the magnitude of the mean of exp(2πi f t). A fixed phase gives 1 and uniform coverage approaches 0. In the 119 Hz run, reply concentration was 0.9914 at 119 Hz and 0.0013 at 120 Hz. Eight equal bins of the nominal 120 Hz cycle had 257 to 282 replies each. Both enqueue and dequeue slipped by 17.98 cycles against that reference. The matched 120 Hz run gave 0.9919 at 120 Hz. There is no measured physical host timestamp. Viewer backend was omitted from the recorded label.

Reject guest RESOURCE_FLUSH dequeue as a host vblank reference for this configuration. Leave the existing vblank schedule intact. A new candidate must expose independent host presentation timing and pass the offset control before steering.

### .2548 to .2549 live update

DWM and Explorer survived. Both architectures detected device removal and recovered D3D11 shared pixels and D3D12 queue fences. All 38 captured Flip11 imports succeeded. The relay errors preceded device recreation. WER listed a same-minute LiveKernelEvent 1a8. Shadows were missing until the user switched windows. The runner stopped at that visual check before the same-version restart.

Run-ShadowRestart.cmd tests a single .2549 restart with a normal topmost window on a white background. Shadow-Watch records mean brightness in a 24-pixel strip at several distances below the visible frame every 200 ms. A value of -1 marks an unavailable sample. Compare samples at the same activation state and DPI before and after the switch prompt. No images are written. The control window does not cover every shell dialog style.

### .2549 restart and .2550 candidate

Both D3D11 probes passed the same-version restart. The adapter returned in 1.63 s at 120 Hz with unchanged DWM and Explorer PIDs. The inactive control returned to the same shadow brightness before activation. The D3D12 probes both failed recreation with E_OUTOFMEMORY. Both logs show a failed DXGI adapter match followed by physical device query failures and VkDevice creation failure. The switch prompt was skipped.

The private vkd3d instance cache previously reused the old instance while the old device was retained. During a package update the new DLL gets an independent cache. A same-version restart exercises the stale cache. Apply patches/experimental/vkd3d-adapter-restart.patch to the vkd3d source after the existing vgpu patch stack and rebuild both release cores. The weak entry now changes on LUID mismatch, with existing devices retaining their references. A missing requested LUID fails explicitly. Old instance destruction cannot clear a newer entry.

The .2550 runner includes the shadow monitor in each stage. SHADOW records the symptom and allows the restart stage to proceed. Check both queue stderr files for the replacement log and both stdout files for new LUID and fence completion. The local cache test uses mocked Vulkan instance creation and destruction. Guest results are still required.

### .2550 validation

Both live update and same-version restart passed D3D11 shared desktop pixels and D3D12 queue fences on x86 and x64. Explorer and DWM survived both. On restart both vkd3d logs confirmed the replacement LUID matched the newly created D3D11 devices. Old lost-device teardown and overlapping cache writer diagnostics were still present. The inactive shadow control recovered to its original profile in both tests. That measurement ended before the visual prompt.

Run-Dialog.cmd is a separate single-restart test. It keeps Dialog-Watch alive through the final manual prompt. It omits the other probe windows to avoid activation changes. The CSV records window identity, focus and luminance outside the frame on three edges. Compare like backgrounds and geometry. A value of -1 means the edge could not be measured. The title-match flag is specific to English. Display outage and the secure desktop can temporarily interrupt sampling.

### Explorer dialog shadow on .2550

The reported Destination Folder Access Denied dialog matched Explorer's OperationStatusWindow in the 05:31 capture. It was foreground, active and held keyboard focus in all 74 initial samples. Windows reported non-client rendering enabled. For the initial 40 stationary samples over white, the left-edge profile was flat at 255 from 2 to 126 pixels. At the final position over a dark background, all nine focused samples measured 12 throughout the bottom strip. All 45 samples after activation moved to the console measured 9 at 2 pixels, 10 at 16 pixels and 12 at 126 pixels, at the same bounds, DPI and underlying window. The console's own active shadow was identical before and after restart. No return to the dialog was observed before capture ended. This rules out missing initial focus and shows a shadow appearing on deactivation. A driver-specific cause remains unconfirmed. No additional restart requested.
