# Windows guest driver 1.0.26335.1700

This release is the stable starting point after the user confirmed that
the scan-line fix resolves the playback timing issue. It includes the
DWM frame-boundary blt timing and video scratch reuse from .1600.
The kernel reports scan position from the existing vsync timer. A late
tick holds the last visible line until the next reported vsync.

Windows Media Player Legacy was the visible timing reproducer outside
Siglus. The standalone EVR probe's black window, the MPC-HC black screen
and playback with the external DXVK D3D9 override are separate results.
This release does not add hardware decoding.

## Archive and installation

`/shared/vgpu3d-archive/1.0.26335.1700/` contains the installable ZIP,
the stable branch and tag as a Git bundle, the prepared vkd3d-proton
source used for both core DLLs, and the SHA-256 manifest. Extract the ZIP,
run `vgpu3d\install.ps1` from elevated PowerShell, and reboot.

## Rebuild

Start a new worktree from `vgpu3d-stable-1.0.26335.1700`. The
[kernel, UMD and vkd3d build commands](stable-1.0.26335.1300.md#local-rebuild)
also apply to this release. The checked-in Triton patch already includes
the frame-boundary changes. For the exact prepared vkd3d sources, extract
`vkd3d-proton-1.0.26335.1700-prepared.tar.xz` from the new archive into
`upstream/`. From upstream v3.1 with its submodules, apply these patches
in order:

1. `patches/vkd3d-proton-vgpu.patch`
2. `patches/experimental/vkd3d-video-process.patch`
3. `patches/experimental/vkd3d-video-scratch.patch`

Use the .1700 installable ZIP as the base for future test packages.
It preserves the exact Venus, DXVK and installer companion files.
