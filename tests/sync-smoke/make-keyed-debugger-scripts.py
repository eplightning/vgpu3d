#!/usr/bin/env python3
"""Build CDB entry-point and thunk breakpoints for an exact x64 Triton image."""
import argparse
import re
import struct
import subprocess
from pathlib import Path


def pe_image(path):
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 6] != b"PE\0\0\x64\x86":
        raise ValueError("Expected an x64 PE image")
    count = struct.unpack_from("<H", data, pe + 6)[0]
    first = pe + 24 + struct.unpack_from("<H", data, pe + 20)[0]
    for section in range(first, first + count * 40, 40):
        if data[section:section + 8].rstrip(b"\0") == b".text":
            code_size, code_rva, _, code_file = struct.unpack_from("<IIII", data, section + 8)
            break
    else:
        raise ValueError("PE image has no code section")
    return (struct.unpack_from("<Q", data, pe + 48)[0],
            struct.unpack_from("<I", data, pe + 8)[0],
            struct.unpack_from("<I", data, pe + 80)[0], code_rva, data[code_file:code_file + code_size])


def write_script(folder, name, commands):
    (folder / name).write_bytes(("\r\n".join(commands) + "\r\n").encode("ascii"))


def breakpoint_at(address, commands, verb="bp"):
    return f'{verb} {address} "{commands.replace(chr(34), chr(92) + chr(34))}"'


def emit(args):
    base, timestamp, _, code_rva, code = pe_image(args.debug_dll)
    shipped_base, shipped_stamp, size, shipped_rva, shipped_code = pe_image(args.driver_dll)
    if (shipped_base, shipped_stamp, shipped_rva, shipped_code) != (base, timestamp, code_rva, code):
        raise ValueError("The packaged image does not match the symbol image")
    symbols = subprocess.check_output(["x86_64-w64-mingw32-nm", "-n", args.debug_dll], text=True)
    names_by_rva = {}
    traced_ddi = re.compile(
        r"triton(?:Flush|ClearRenderTarget|ResourceCopy|CopyResource|ResourceMap|ResourceUnmap|"
        r"OpenResource|AcquireResource|ReleaseResource|ResourceAcquire|ResourceRelease|"
        r"QueryEnd|QueryGetData|PresentEnsureKernelContext|DxgiResolveSharedResource)"
    )
    for match in re.finditer(r"(?m)^([0-9a-fA-F]+) [tT] (triton[A-Z]\w*)$", symbols):
        address, name = match.groups()
        if not traced_ddi.match(name):
            continue
        rva = int(address, 16) - base
        if code_rva <= rva < code_rva + len(code):
            names_by_rva.setdefault(rva, []).append(name)
    if not names_by_rva:
        raise ValueError("No Triton functions found")

    args.output.mkdir(parents=True, exist_ok=True)
    write_script(args.output, "keyed-start.dbg", [
        'sxe -c "$$><keyed-module.dbg" ld:vgpu_d3d11.dll',
        "sxn out",
        "sxd ibp",
        "g",
    ])
    stamp = "dwo(vgpu_d3d11+dwo(vgpu_d3d11+0x3c)+8)"
    image_size = "dwo(vgpu_d3d11+dwo(vgpu_d3d11+0x3c)+0x50)"
    write_script(args.output, "keyed-module.dbg", [
        "lmv m vgpu_d3d11",
        f".if (({stamp} == 0x{timestamp:x}) & ({image_size} == 0x{size:x})) "
        '{ $$><keyed-breakpoints.dbg } .else { .echo VGPU_IMAGE_MISMATCH }',
        "g",
    ])

    commands = ['.printf "VGPU_TRACE_ARMED pid=%x\\n", @$tpid']
    for rva, names in names_by_rva.items():
        if "tritonDxgiResolveSharedResource" in names:
            text = '.printf "UMD tritonDxgiResolveSharedResource pid=%x tid=%x dev=%p res=%p\\n", @$tpid, @$tid, poi(@rcx), poi(@rcx+8); gc'
        else:
            text = f'.printf "UMD {"|".join(names)} pid=%x tid=%x res=%p arg3=%p\\n", @$tpid, @$tid, @rdx, @r8; gc'
        commands.append(breakpoint_at(f"vgpu_d3d11+0x{rva:x}", text, "bu"))
    for name in (
        "CreateContextVirtual", "CreateKeyedMutex", "CreateKeyedMutex2", "OpenKeyedMutex",
        "OpenKeyedMutex2", "OpenKeyedMutexFromNtHandle", "CreateSynchronizationObject*",
        "OpenSyncObjectFromNtHandle", "ShareObjects", "Render", "SubmitCommandToHwQueue",
    ):
        commands.append(breakpoint_at("win32u!NtGdiDdDDI" + name,
            f'.printf "KMT {name} pid=%x tid=%x arg=%p\\n", @$tpid, @$tid, @rcx; gc', "bm"))

    special = {
        "AcquireKeyedMutex": "keyed-acquire.dbg",
        "AcquireKeyedMutex2": "keyed-acquire.dbg",
        "ReleaseKeyedMutex": "keyed-release.dbg",
        "ReleaseKeyedMutex2": "keyed-release.dbg",
        "SignalSynchronizationObjectFromGpu": "keyed-sync-object.dbg",
        "SignalSynchronizationObjectFromGpu2": "keyed-signal2.dbg",
        "SignalSynchronizationObjectFromCpu": "keyed-sync-object.dbg",
        "WaitForSynchronizationObjectFromGpu": "keyed-sync-object.dbg",
        "WaitForSynchronizationObjectFromCpu": "keyed-sync-object.dbg",
        "OpenResourceFromNtHandle": "keyed-open-resource.dbg",
        "OpenSyncObjectFromNtHandle2": "keyed-open-sync.dbg",
        "SubmitCommand": "keyed-submit.dbg",
    }
    for name, script in special.items():
        commands.append(breakpoint_at("win32u!NtGdiDdDDI" + name, f"$$><{script}", "bm"))
    chunks = []
    for offset in range(0, len(commands), 6):
        name = f"keyed-breakpoints-{offset // 6:02}.dbg"
        write_script(args.output, name, commands[offset:offset + 6])
        chunks.append(f"$$><{name}")
    write_script(args.output, "keyed-breakpoints.dbg", chunks)
    write_script(args.output, "keyed-acquire.dbg", [
        '.printf "KMT_ACQUIRE pid=%x tid=%x mutex=%x key=%I64x\\n", @$tpid, @$tid, dwo(@rcx), poi(@rcx+8)',
        "r @$t8 = @rcx",
        breakpoint_at("poi(@rsp)", "$$><keyed-acquire-return.dbg", "bp /1"),
        "gc",
    ])
    write_script(args.output, "keyed-acquire-return.dbg", [
        '.printf "KMT_ACQUIRE_RETURN pid=%x tid=%x status=%x fenceValue=%I64x\\n", @$tpid, @$tid, @eax, poi(@$t8+0x18)',
        "gc",
    ])
    write_script(args.output, "keyed-release.dbg", [
        '.printf "KMT_RELEASE pid=%x tid=%x mutex=%x key=%I64x fenceValue=%I64x\\n", @$tpid, @$tid, dwo(@rcx), poi(@rcx+8), poi(@rcx+0x10)',
        "k 6", "gc",
    ])
    write_script(args.output, "keyed-sync-object.dbg", [
        '.printf "KMT_SYNC pid=%x tid=%x contextOrDevice=%x count=%x handles=%p fencePayload=%p\\n", @$tpid, @$tid, dwo(@rcx), dwo(@rcx+4), poi(@rcx+8), poi(@rcx+0x10)',
        "ln @rip",
        ".if ((dwo(@rcx+4) > 0) & (poi(@rcx+8) != 0)) { dd poi(@rcx+8) L1 }",
        ".if ((dwo(@rcx+4) > 0) & (poi(@rcx+0x10) != 0)) { dq poi(@rcx+0x10) L1 }",
        "gc",
    ])
    write_script(args.output, "keyed-signal2.dbg", [
        '.printf "KMT_SIGNAL2 pid=%x tid=%x count=%x flags=%x contexts=%x payload=%p\\n", @$tpid, @$tid, dwo(@rcx), dwo(@rcx+0x10), dwo(@rcx+0x14), poi(@rcx+0x20)',
        ".if ((dwo(@rcx) > 0) & (poi(@rcx+8) != 0)) { dd poi(@rcx+8) L1 }",
        ".if ((dwo(@rcx+0x14) > 0) & (poi(@rcx+0x18) != 0)) { dd poi(@rcx+0x18) L1 }",
        ".if ((dwo(@rcx) > 0) & (poi(@rcx+0x20) != 0)) { dq poi(@rcx+0x20) L1 }",
        "gc",
    ])
    write_script(args.output, "keyed-submit.dbg", [
        '.printf "KMT_SUBMIT pid=%x tid=%x contextCount=%x context0=%x\\n", @$tpid, @$tid, dwo(@rcx+0x18), dwo(@rcx+0x1c)',
        "gc",
    ])
    for name, register, output in (
        ("open-resource", "$t10",
         '.printf "KMT_OPEN_RESOURCE_RETURN pid=%x status=%x NT=%p resource=%x mutex=%x sync=%x\\n", @$tpid, @eax, poi(@$t10+8), dwo(@$t10+0x50), dwo(@$t10+0x54), dwo(@$t10+0x64)'),
        ("open-sync", "$t11",
         '.printf "KMT_OPEN_SYNC_RETURN pid=%x status=%x NT=%p device=%x sync=%x\\n", @$tpid, @eax, poi(@$t11), dwo(@$t11+8), dwo(@$t11+0x10)'),
    ):
        write_script(args.output, f"keyed-{name}.dbg", [
            f"r @{register} = @rcx",
            breakpoint_at("poi(@rsp)", f"$$><keyed-{name}-return.dbg", "bp /1"),
            "gc",
        ])
        write_script(args.output, f"keyed-{name}-return.dbg", [output, "gc"])
    print(f"{len(names_by_rva)} Triton function breakpoints")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("debug_dll", type=Path)
    parser.add_argument("driver_dll", type=Path)
    parser.add_argument("output", type=Path)
    emit(parser.parse_args())
