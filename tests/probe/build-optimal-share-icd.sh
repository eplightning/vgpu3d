#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
source="$root/upstream/triton/mesa/src/virtio/vulkan"
build="$root/out/triton-venus-build-rel"
output="$root/out/venus-optimal-share"
mkdir -p "$output"
backup=$(mktemp -d "$output/restore.XXXXXX")
for file in vn_image.c vn_physical_device.c; do
    cp "$source/$file" "$backup/$file"
done
restore_sources() {
    for file in vn_image.c vn_physical_device.c; do
        mv "$backup/$file" "$source/$file"
        touch "$source/$file"
    done
    rmdir "$backup"
}
trap restore_sources EXIT

python3 - "$source" <<'PY'
from pathlib import Path
import sys

root = Path(sys.argv[1])
image = root / 'vn_image.c'
s = image.read_text()
old = 'if (create_info->tiling == VK_IMAGE_TILING_OPTIMAL && linear_ok &&'
new = '''const char *test_optimal = getenv("VN_TEST_EXTERNAL_OPTIMAL");
   const bool test_native_optimal = test_optimal && !strcmp(test_optimal, "1");
   if (create_info->tiling == VK_IMAGE_TILING_OPTIMAL && linear_ok && !test_native_optimal &&'''
assert s.count(old) == 1
s = s.replace(old, new)
old = 'if (DETECT_OS_WINDOWS && result == VK_ERROR_FORMAT_NOT_SUPPORTED &&'
new = '''const char *experimental = getenv("VN_TEST_EXTERNAL_OPTIMAL");
      if (DETECT_OS_WINDOWS && !(experimental && !strcmp(experimental, "1")) &&
          result == VK_ERROR_FORMAT_NOT_SUPPORTED &&'''
assert s.count(old) == 1
s = s.replace(old, new)
old = "      result = vn_image_create(dev, pCreateInfo, alloc, &img);"
new = r'''      if (DETECT_OS_WINDOWS && external_info && getenv("VN_TEST_EXTERNAL_OPTIMAL"))
         vn_log(dev->instance, "optimal-share probe forwarded fmt=%d %ux%u tiling=%d",
                pCreateInfo->format, pCreateInfo->extent.width, pCreateInfo->extent.height,
                pCreateInfo->tiling);
      result = vn_image_create(dev, pCreateInfo, alloc, &img);'''
assert s.count(old) >= 1
s = s.replace(old, new, 1)
image.write_text(s)
physical = root / 'vn_physical_device.c'
s = physical.read_text()
old = 'if (info->tiling == VK_IMAGE_TILING_OPTIMAL) {'
new = '''const char *test_optimal = getenv("VN_TEST_EXTERNAL_OPTIMAL");
   if (info->tiling == VK_IMAGE_TILING_OPTIMAL &&
       !(test_optimal && !strcmp(test_optimal, "1"))) {'''
assert s.count(old) == 1
physical.write_text(s.replace(old, new))
PY

ninja -j "${VGPU_BUILD_JOBS:-6}" -C "$build" src/virtio/vulkan/vulkan_virtio.dll
x86_64-w64-mingw32-strip -o "$output/venus-optimal-test.dll" "$build/src/virtio/vulkan/vulkan_virtio.dll"
