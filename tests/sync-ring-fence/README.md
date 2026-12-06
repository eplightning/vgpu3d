# Venus queue fence with a host sequence dependency

Copy this folder into the Windows VM. Install .2401 using
`vgpu3d/install.ps1` as administrator. Run
`Run-RingFenceCheck.cmd` and share the `vgpu-ring-fence-*` folder
created on the desktop. The runner uses its private x64 Venus DLL
in-process and needs no registry edits.

The probe holds A's GPU fill behind a Vulkan timeline semaphore and
lets B submit a fill on a second context. The marker sends a decoder
wake and sequence dependency in the same fenced control-queue request
on the target Vulkan queue's timeline. The request returns to the
caller before the GPU fence completes. The test prints whether each
sequence was still pending at arm time, checks both marker events and
the actual Vulkan fences before releasing A, and verifies the two
buffer writes after completion.

An early marker on A would rule out this path. B's failure to complete
before release leaves independence inconclusive. If both submissions
were already decoded, the run still checks GPU ordering but does not
prove the host had to wait for decoding.

The idle sample measures API call to event observed, including the
escape, virtio response, DPC, and Windows event wait. The test build
uses the existing Triton drain for normal applications. This tests the
new producer-side marker before it is connected to WDDM fence
retirement.

## Native vkd3d queue check

With .2401 already installed, run `Run-Vkd3dMarkerCheck.cmd` from the
unpacked probe folder. The probe loads its adjacent private Venus DLL
by absolute path before creating DXVK or vkd3d devices. Both backends
load it as `vulkan-1.dll`. The runner writes a summary on the Windows
desktop and times out after 15 seconds.

The checker loads the release vkd3d and DXVK DLLs from the probe folder.
It gets the Vulkan queue from vkd3d's interop interface and holds that
queue with a Vulkan timeline semaphore. It then submits a D3D12 copy
and fence signal. While serializing access to the native queue, it
arms the same .2401 Venus marker. It checks that both the marker and
the D3D12 fence stay pending while the semaphore is held, then releases
it, observes both completions, and verifies the readback bytes. The
lock timing includes rendezvous with vkd3d's submission thread.
Triton's WDDM packet retirement remains outside this test.

From the source worktree, build the probe with:

```sh
mkdir -p out/sync-ring-fence
x86_64-w64-mingw32-g++ -std=c++17 -Wall -Wextra -Werror -O2 -fno-devirtualize \
  -municode -static -s -I upstream/triton/mesa/include tests/sync-ring-fence/check-vkd3d-marker.cpp \
  -o out/sync-ring-fence/Check-Vkd3dMarker.exe -ldxguid -luuid
```

Package the resulting EXE, the two runner scripts, the private DLL
from `build-probe-icd.sh` copied under the name `vulkan-1.dll`, and
the release x64 DXVK DXGI and vkd3d core DLLs.

## Cross-context WDDM gate check

Run `Run-WddmGateCheck.cmd` with .2401 installed. This extends the
two-context check with one WDDM monitored-fence dependency. After B
completes its independent fill, the probe arms a legacy gate behind
A's sequence marker. It submits the gate on B's WDDM context and
queues a GPU monitored-fence signal there. That fence must stay
pending while A is held and signal after A is released, in less than
the kernel's gate deadline. An ungated monitored fence on B is the
control. If A's marker remains pending after the normal release, the
probe sends a direct decoder wake through the .2401 escape and checks
both A and B again. The test isolates WDDM fence retirement
from Triton's present paths and uses the existing KMD.

## Windows scheduler wait check

Run `Run-WddmSchedulerCheck.cmd` with .2401 installed. Windows holds B
on a monitored fence. A third graphics context must finish its GPU
fill and WDDM fence while A and B remain pending. The test uses A's
ordinary release path and relays the successful host marker to the
monitored fence on a test thread. It checks that B then retires.

Build the runner's EXE from the source worktree with:

```sh
x86_64-w64-mingw32-g++ -std=c++20 -Wall -Wextra -Werror -O2 -municode -static -s \
  -isystem out/winddk -include vgpu_mingw_ddk.h \
  -I upstream/triton/mesa/include tests/sync-ring-fence/check-ring-fence.cpp \
  -ldxguid -luuid -o out/sync-ring-fence/Check-RingFence.exe
```

## Context progress on .2413

With .2413 active, run the bundled Run-DirectFenceProgress.cmd. Keep the
host sync-file workaround and close other D3D12 workloads for the short
check. The runner uses a private x64 ICD and saves a desktop summary.

The probe uses the same shared fence and Venus GPU signal entry points
as Triton. A second graphics context queues a GPU wait and a trailing
signal. A third submits a Vulkan fill and its own WDDM signal while the
producer is held. The log records independent submission, GPU
readback, and WDDM completion separately. It also records whether an
ordinary producer release sufficed before trying the out-of-band wake.

Exit code 0 means the GPU dependency was enforced, the independent
context completed while the producer was held, and ordinary release
sufficed. Exit code 2 means the dependency was enforced but independent
progress or ordinary release was blocked. The log reports KMD paging
write attribution separately.


## Shared D3D12 fence on .2421

Run the bundled Run-D3D12FenceInterop.cmd with .2421 installed. The
probe creates the system D3D12 device through the same default-adapter
entry point as tearcheck, then reuses the installed x64 Venus ICD that
D3D12 loaded. It checks the adapter LUID and public Vulkan timeline
import capabilities. The private Venus GPU signal is tested against a
shared NT fence created by system D3D12. The probe holds the Vulkan
producer, checks that the dependent D3D12 completion stays pending,
then releases the producer and verifies the Vulkan fill and D3D12 copy.
The Windows desktop summary records the loaded ICD path. Public Vulkan
imports and D3D12-to-Vulkan GPU waits remain open.

If Venus rejects the D3D12 handle, the probe reports its NT object type,
tries monitored-fence open flags on the matching WDDM device, and opens
a WDDM-created control fence through the same Venus entry point. It then
logs Vulkan and D3D12 teardown in order. Exit code 2 identifies a blocked
import with successful cleanup.
## Validating the reverse bridge

On driver `1.0.26335.2430`, run `Run-BridgeRecovery.cmd` as Administrator. The
suite exercises the private Venus shared-fence wait on x64 and x86, including
completion above 32 bits, waiting on an already completed fence, timeout,
and explicit cancellation. The reverse check arms a higher fence target before
a lower target on the same import. It verifies that the lower dependency
completes with the higher target still held. It then closes the bridge with two
other targets pending. The cross-process round trip waits and signals through
the same import in the Vulkan child.

The runner also enables the experimental Vulkan import endpoints for two probe
processes. They import a D3D12 NT fence into a timeline semaphore, close the
original handle, then exercise `vkQueueSubmit`, `vkQueueSubmit2`, counter
queries, mixed host waits, and `vkSignalSemaphore` on x64 and x86. Both
submission APIs also signal the same imported semaphore twice, with the second
batch waiting on the first signal and a D3D12 queue waiting on the final value.
Separate export cases ask native D3D12 to open a Vulkan-created fence, exchange
GPU signals in both directions, and reopen a retained NT handle after Vulkan
destroys its semaphore. If D3D12 rejects the handle, the probe tries native
D3D12 and raw WDDM control handles on the same adapter. Named handles, sparse
submission remain outside the experimental path.

The vkd3d cases create devices from the installed vkd3d core, verify Vulkan
creation, export, and import in the Venus log, and round trip an
`ID3D12Fence` through two queues after re-exporting the imported handle. A short
regular-versus-shared comparison reports 128 queue-signal-to-event samples
and process CPU time per case and architecture.

Run `Run-Vkd3dFenceTiming.cmd` in a normal Windows session on the same driver
to compare a native WDDM completion event with vkd3d's completion event for
the same shared fence. It measures GPU queue signals and direct CPU signals
under the default timer resolution and with a process-local 1 ms request.
It also calibrates the thread-pool timer and reports signal API time
separately. Copy the full Desktop `vgpu-vkd3d-fence-timing-*/summary.txt` to
`/shared`.

The suite restarts the adapter once with public GPU signals held on x64. The
old Vulkan wait must return `VK_ERROR_DEVICE_LOST` with the D3D12 fence
unchanged. After the adapter is healthy, the runner verifies a
fresh cross-process round trip on both architectures even if the old wait
failed. All logs are collected in one Desktop folder.
