#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
source="$root/upstream/triton/mesa/src/virtio/vulkan/vn_renderer_virtgpu_win32.c"
build="$root/out/triton-venus-build-rel"
output="$root/out/sync-ring-fence"
mkdir -p "$output"
backup=$(mktemp "$output/renderer.XXXXXX")
cp "$source" "$backup"
restore_renderer() {
    mv "$backup" "$source"
}
trap restore_renderer EXIT
cat "$(dirname "$0")/venus-marker.inc" >> "$source"
ninja -C "$build" src/virtio/vulkan/vulkan_virtio.dll
x86_64-w64-mingw32-strip -o "$output/vulkan_virtio_probe.dll" "$build/src/virtio/vulkan/vulkan_virtio.dll"
