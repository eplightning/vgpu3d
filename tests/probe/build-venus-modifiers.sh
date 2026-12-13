#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
probe="$root/tests/probe"
out="$root/out/vgpu-venus-modifiers"
icd=${1:?Pass the unmodified release vulkan_virtio.dll from the driver package}
mkdir -p "$out"
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -Wno-missing-field-initializers -static -s \
    -I"$root/upstream/triton/mesa/include" "$probe/check-venus-modifiers.cpp" -o "$out/Check-VenusModifiers.exe"
cp "$icd" "$out/venus-probe.dll"
sed 's/\r\?$/\r/' "$probe/Run-VenusModifiers.cmd" >"$out/Run-VenusModifiers.cmd"
(cd "$out" && sha256sum Check-VenusModifiers.exe venus-probe.dll Run-VenusModifiers.cmd > SHA256SUMS)
