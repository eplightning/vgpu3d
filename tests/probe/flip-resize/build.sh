#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
src=tests/probe/flip-resize
out=out/vgpu-flip-resize
driver=${1:?Path to installed release vulkan_virtio.dll}
presentmon=${2:?Path to PresentMon.exe}
mkdir -p "$out"
bash tests/probe/build-venus-modifiers.sh "$driver"
python3 tests/probe/modifier-share/build.py
x86_64-w64-mingw32-g++ -O2 -std=c++17 -Wall -Wextra -Werror -static -s "$src/check.cpp" -o "$out/Check-FlipResize.exe" -ld3d11 -ldxgi -lgdi32 -ldwmapi
cp out/vgpu-venus-modifiers/{Check-VenusModifiers.exe,venus-probe.dll} "$out/"
cp out/venus-modifier-share/vgpu-modifier-share/{Check-Share.exe,venus-modifiers.dll} "$out/"
cp "$presentmon" "$out/PresentMon.exe"
for file in "$src"/Run.{cmd,ps1} tests/probe/unreal-freeze/Capture-UnrealFreeze.ps1; do
    sed 's/\r\?$/\r/' "$file" >"$out/${file##*/}"
done
(cd "$out" && sha256sum *.exe *.dll *.ps1 *.cmd > SHA256SUMS)
