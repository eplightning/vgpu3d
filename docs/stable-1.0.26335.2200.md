# Windows guest driver 1.0.26335.2200

This is the stable video playback baseline. The Windows VM at 120 Hz
played the standalone Media Foundation EVR MP4 and WMV startup samples in
both 32-bit and 64-bit processes. All four showed moving video in the
native EVR window. The comparison used short video-only samples.
Earlier builds verified the scan-line timing fix, MPC-HC stock EVR
and Windows Media Player Legacy playback.

The package retains the .2000 kernel and presentation path. It adds
video processor letterboxing from .2100 and bob deinterlacing for
mixed-interlace input in .2200. It uses the same Venus and DXVK binaries
as .2000.

## Archive and installation

The unpacked package is in `/shared/vgpu3d-evr-mixed-interlace-test-2200/`.
Run `vgpu3d/install.ps1` in elevated PowerShell and reboot. The
`/shared/vgpu3d-archive/1.0.26335.2200/` archive contains the package ZIP,
the Git bundle, the prepared vkd3d-proton source, and SHA-256 checksums.

## Rebuild

Start a new worktree from `vgpu3d-stable-1.0.26335.2200`. The
[kernel, UMD and vkd3d build commands](stable-1.0.26335.1300.md#local-rebuild)
apply. The Triton patch used by local preparation includes the .2200
DDI changes. Extract the .2200 prepared vkd3d-proton archive into
`upstream/` for the source used to build both core DLLs. To prepare that
same source from the .1700 vkd3d source archive, apply:

1. `patches/experimental/vkd3d-video-letterbox-after-1700.patch`
2. `patches/experimental/vkd3d-video-bob-after-2100.patch`

Use a fresh extraction of the .2200 driver ZIP as the base for new test
packages. Replace the rebuilt files and give the package a new INF
version.
