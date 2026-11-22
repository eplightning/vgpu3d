#!/bin/bash
# Usage: build/build_kmd3d.sh [debug|release] [srcroot]
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
S=${2:-$R/src/kmd3d}
O=$R/out/kmd3d
V=$S/viogpu
kits=10.0.26100.0
wdk=$R/toolchain/wdk/c/Include/$kits
sdk=$R/toolchain/sdk/c/Include/$kits
flags=(--target=x86_64-pc-windows-msvc /nologo /c /kernel /Z7 /GS- /Zc:wchar_t /Gy
       /DPOOL_NX_OPTIN=1 /DWINNT=1 /D_WIN32_WINNT=0x0A00 /DNT_UP=1 /DVIOGPU_3D=1 /D_KERNEL_MODE=1 /D_AMD64_ /DAMD64)
case ${1:-debug} in
  debug) flags+=(/DDBG=1 /DDBG_VERBOSE=1 /O1) ;;
  release) flags+=(/DNDEBUG /DDBG=0 /O2) ;;
  *) echo "Expected debug or release" >&2; exit 2 ;;
esac
python3 -I "$R/build/casefix_overlay.py" "$O/incfix" "$S" "$R/src/include" "$sdk" "$wdk"
# clang-cl rejects MSVC's forceinline attribute after a lambda parameter list.
python3 - "$V" "$O" <<'PYTHON'
import json
import sys
from pathlib import Path

source, output = map(Path, sys.argv[1:])
overlay = []
for name in ("common/linked_list.h", "viogpu3d/viogpu_allocation.cpp"):
    original = (source / name).resolve()
    translated = output / original.name
    translated.write_bytes(original.read_bytes().replace(
        b"[[msvc::forceinline]]", b"__attribute__((always_inline))"))
    overlay.append({"type": "file", "name": str(original), "external-contents": str(translated)})
(output / "clang-overlay.json").write_text(json.dumps({
    "version": 0, "use-external-names": False, "roots": overlay}))
PYTHON
flags+=(/clang:-ivfsoverlay "/clang:$O/clang-overlay.json")
for dir in "$O/incfix" "$wdk/km" "$wdk/shared" "$sdk/um" "$sdk/shared" "$wdk/km/crt" \
           "$R/build/stubs" "$V/common" "$V/shared" "$V/viogpu3d" "$S/VirtIO" "$S/VirtIO/windows" \
           "$S/VirtIO/linux" "$S"; do
  flags+=(-imsvc "$dir")
done
shopt -s nullglob
sources=("$S"/VirtIO/*.c "$S"/VirtIO/windows/*.c
         "$V/common/"{edid,viogpu_idr,viogpu_pci,viogpu_pnp_fixup,viogpu_queue,baseobj,bitops}.cpp
         "$V/viogpu3d/"{driver,viogpu_command,viogpu_device,viogpu_allocation,viogpu_adapter,viogpu_vidpn}.cpp
         "$R/build/kshim.c")
objects=()
for src in "${sources[@]}"; do
  obj="$O/${src##*/}.obj"
  clang-cl "${flags[@]}" "/Fo$obj" "$src" >"$obj.log" 2>&1 || { cat "$obj.log" >&2; exit 1; }
  objects+=("$obj")
done
lld-link /nologo /driver /subsystem:native,10.0 /tsaware:no /entry:DriverEntry /nodefaultlib /machine:x64 /debug "/pdb:$O/viogpu3d.pdb" \
  /section:INIT,erd /section:.text,erp /section:.rdata,rp /section:.data,rwp /section:.pdata,rp /merge:.retplne=.rdata \
  /opt:ref /opt:icf /align:4096 /base:0x10000 /release "/out:$O/viogpu3d.sys" "${objects[@]}" \
  "-libpath:$R/toolchain/wdk/c/Lib/$kits/km/x64" ntoskrnl.lib hal.lib wmilib.lib displib.lib wdmsec.lib bufferoverflowfastfailk.lib
ls -l "$O/viogpu3d.sys" "$O/viogpu3d.pdb"
