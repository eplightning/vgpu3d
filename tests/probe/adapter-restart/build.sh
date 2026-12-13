#!/usr/bin/env bash
cd "$(dirname "$0")/../../.."
out=${1:-out/adapter-restart}
set -eu
for a in x64 x86;do
 t=x86_64; [ "$a" = x64 ] || t=i686
 mkdir -p "$out"/$a
 $t-w64-mingw32-g++ -O2 -std=c++17 -Wall -Wextra -Werror -static -s tests/probe/adapter-restart/check.cpp -o "$out"/$a/Check-Recreate.exe -ld3d11 -ld3d12 -ldxgi -lgdi32 -ldwmapi
done
x86_64-w64-mingw32-gcc -O2 -s -Iout/winddk -Isrc/kmd3d/viogpu/shared tests/sync-smoke/read-sync-timing.c -o "$out"/Read-Timing.exe
