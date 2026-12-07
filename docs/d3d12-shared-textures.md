# D3D12 shared texture opens

Triton opens supported textures that carry compatible shared-allocation
metadata by default. D3D11 producers register this metadata today. D3D12
consumes NT handles, and D3D9On12 uses the same DDI with legacy KMT handles.
The importer checks the live allocation and rebuilds the producer's linear
layout. Unsupported formats, shapes, or missing metadata fail the open.

Ordinary D3D12 and D3D9On12 texture creation follows its existing path.
The tested D3D12 native and On12 sharing requests could not be distinguished
from private creates in either Triton's create arguments or the KMD's
allocation flags. Textures created by D3D12 or D3D9On12 without compatible
metadata therefore cannot be opened through this aliasing path.

`VGPU_D3D12_SHARE_TEXTURE_PROBE=1` enables the experimental broad backing policy
in the launched process. It can affect private textures and windowed
swapchains. GravityMark and stock D3D9On12 Heaven hung under this policy.
Keep the variable unset for normal use. The separate Venus optimal tiling
test passed its patterned readbacks on one host. The production import
contract and presentation path continue to use the existing linear layout.

## Validation

The .2499 candidate enables the consumer path with the variable unset.
Run the D3D11-producer matrix and the D3D11-backed WPF D3DImage checks in
both architectures. The game sanity batch uses one probe-off launch
each for GravityMark and stock D3D9On12 Heaven.

For the last broad-backing check, enable these text trace events in QEMU:

```
virtio_gpu_cmd_res_create_blob
virtio_gpu_cmd_res_unref
```

With the QEMU log backend, pass an event file containing these names via
`-trace events=/path/to/events` and retain the text log. With an existing
text log and monitor, the events can also be enabled live with
`trace-event virtio_gpu_cmd_res_create_blob on` and the matching unref command.
Start the sampler on the host before launching one probe-on GravityMark run:

```sh
python3 Count-HostBlobResources.py QEMU_PID /path/to/qemu.log --seconds 90 > blob-fds.csv
```

If the renderer is a separate process and its PID is known, include
`--renderer-pid PID`. Keep a few seconds of idle baseline and note when
GravityMark stalls or exits. Save the CSV, the corresponding trace slice,
and the Windows run folder. The blob counter follows create/unref commands,
so failed creates can inflate its tracked count. It counts IDs seen in
the trace, which is a delta when tracing starts on an already-running VM.
Descriptor growth shows export pressure. A process near its soft descriptor
limit or reporting `EMFILE` would support exhaustion as the cause.
