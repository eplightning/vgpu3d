#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
source="$root/upstream/triton/mesa/src/virtio/vulkan/vn_renderer_virtgpu_win32.c"
header="$root/upstream/triton/mesa/src/virtio/virtio-gpu/wddm_hw.h"
build="$root/out/triton-venus-build-rel"
output="$root/out/sync-ring-fence"
mkdir -p "$output"
backup=$(mktemp "$output/renderer.XXXXXX")
header_backup=$(mktemp "$output/wddm_hw.XXXXXX")
cp "$source" "$backup"
cp "$header" "$header_backup"
restore_renderer() {
    mv "$backup" "$source"
    mv "$header_backup" "$header"
    touch "$source" "$header"
}
trap restore_renderer EXIT
sed 's/^static __inline /static inline /' "$root/src/kmd3d/viogpu/shared/viogpum.h" > "$header"
cat "$(dirname "$0")/venus-marker.inc" >> "$source"
ninja -C "$build" src/virtio/vulkan/vulkan_virtio.dll
x86_64-w64-mingw32-strip -o "$output/vulkan_virtio_probe.dll" "$build/src/virtio/vulkan/vulkan_virtio.dll"
