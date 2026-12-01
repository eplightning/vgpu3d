# Windows guest driver 1.0.26335.1300

This is the VM-tested starting point for the Windows driver. The modern
Windows Media Player plays smoothly. Siglus plays the previously skipped
WMV clip through stock D3D9On12, with some stutter. The same clip has
corrupted frames with the external game-local DXVK D3D9 override.
Hardware video decoding is unavailable in the tested VM.

The baseline combines the .3300 shared-texture lifetime and NV12 blit code
with the WDDM video-processing node, Triton video DDI and vkd3d video
processor. The release INF enables the processing node. Triton enumerates
a compatibility profile to let the Windows runtime load the processor
while reporting zero supported decode configurations. The package keeps
the .3300 Venus, DXVK and other companion binaries.

## Archive and installation

The archive is in `/shared/vgpu3d-archive/1.0.26335.1300/`. It contains
the installable ZIP, a Git bundle containing the stable branch and tag,
the prepared vkd3d-proton source used for both core builds, and
`SHA256SUMS`. Extract the driver ZIP, run `vgpu3d\install.ps1` in an
elevated PowerShell window, and reboot.

## Local rebuild

Create a new worktree from the stable tag for follow-up changes. From a
fresh checkout, prepare the pinned SDK, WDK and patched Mesa source with:

```sh
python3 -c 'import runpy; runpy.run_path("build/build_local.py")["prepare"]()'
bash build/build_kmd3d.sh release
bash build/build_umd.sh 32 --driver-only
bash build/build_umd.sh 64 --driver-only
```

These commands use the same source as .1300. The Triton changes are
already in `patches/triton-mesa-vgpu-m1.patch`. Extract the archive's
`vkd3d-proton-1.0.26335.1300-prepared.tar.xz` into `upstream/` to use
the exact prepared vkd3d source, including its subprojects. To start
from upstream v3.1 with its submodules instead, apply
`patches/vkd3d-proton-vgpu.patch` followed by
`patches/experimental/vkd3d-video-process.patch`.

With MinGW, Meson, Ninja and Wine's `widl` on PATH:

```sh
for bits in 32 64; do
    meson setup "out/vkd3d${bits}-build" upstream/vkd3d-proton \
        --cross-file "upstream/vkd3d-proton/build-win${bits}.txt" \
        --buildtype=release -Denable_tests=false -Denable_extras=false
    ninja -C "out/vkd3d${bits}-build" libs/d3d12core/d3d12core.dll
done
```

For follow-up test packages, use a fresh extraction of the archived ZIP
as the package base. Replace `viogpu3d.sys` and its matching PDB from
`out/kmd3d/`, both Triton DLLs from `out/umd3d/`, and the rebuilt
vkd3d core DLLs as needed. Strip the core DLLs with the corresponding
MinGW strip tools and keep their installed names
`vkd3d32_d3d12core.dll` and `vkd3d_d3d12core.dll`. Give each new
test package a newer INF version. The generic `build_local.py release`
package uses the upstream release as its base and does not package
these video-enabled vkd3d cores.
