#!/usr/bin/env python3
"""Build a Windows guest driver package against the pinned vgpu3d release."""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
from datetime import datetime, timedelta, timezone
from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import ZIP_DEFLATED, ZipFile

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / "toolchain/cache"
OUT = ROOT / "out"
KITS = "10.0.26100.0"
NUGET = "https://api.nuget.org/v3-flatcontainer"
TRITON = "66a6571f07d7c7041efee51d63fa89a018b0783a"
RELEASE = "https://github.com/fastchain/vgpu3d/releases/download/v1.0.26313.18562"


def fetch(name, url, digest):
    path = CACHE / name
    if not path.exists():
        with TemporaryDirectory(dir=CACHE) as temp:
            download = Path(temp) / name
            subprocess.run(["curl", "-fLsS", "--retry", "3", url, "-o", download], check=True)
            verify(download, digest)
            download.rename(path)
    else:
        verify(path, digest)
    return path


def verify(path, expected):
    with path.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
            raise SystemExit(f"Checksum mismatch for {path}")


def kit(kind, package, digest):
    name = f"{package}.10.0.26100.1.nupkg"
    archive = fetch(name, f"{NUGET}/{package}/10.0.26100.1/{name}", digest)
    target = ROOT / "toolchain" / kind
    if not target.exists():
        with TemporaryDirectory(dir=target.parent) as temp, ZipFile(archive) as files:
            for member in files.namelist():
                if member.startswith((f"c/Include/{KITS}/", f"c/Lib/{KITS}/km/x64/")):
                    files.extract(member, temp)
            Path(temp).rename(target)
    return target / "c/Include" / KITS


def prepare():
    CACHE.mkdir(parents=True, exist_ok=True)
    sdk = kit("sdk", "microsoft.windows.sdk.cpp", "b4730a467a8f29145fc0136b2b3f626767e985f6aa6e32f1352953c38d6ff5d2")
    wdk = kit("wdk", "microsoft.windows.wdk.x64", "247b2919ae451f65ba5f1cd51c7c39730fb0fc383d607f3e8ab317fddc8a8239")
    headers = OUT / "winddk"
    headers.mkdir(parents=True, exist_ok=True)
    names = ("d3d10TokenizedProgramFormat.hpp d3d11TokenizedProgramFormat.hpp d3d12TokenizedProgramFormat.hpp "
             "d3d10umddi.h d3d12umddi.h d3dkmddi.h d3dkmdt.h d3dumddi.h dxgiddi.h dxmini.h d3dkmthk.h d3dukmdt.h")
    for name in names.split():
        source = next(path for root in (wdk, sdk) for path in root.rglob(name))
        shutil.copyfile(source, headers / name)
    (headers / "vgpu_mingw_ddk.h").write_text("#pragma once\n#include <sal.h>\n#ifndef _Maybenull_\n#define _Maybenull_\n#endif\n")

    mesa = ROOT / "upstream/triton/mesa"
    if not mesa.exists():
        archive = fetch("triton.tar.gz", f"https://codeload.github.com/osy/virtio-win-mesa/tar.gz/{TRITON}",
                        "05154da86d9f6be27fd76128978fe0fff36f6ba9e33e7df4e2acb4668da5b163")
        mesa.parent.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(dir=mesa.parent) as temp:
            subprocess.run(["tar", "-xzf", archive, "--strip-components=1", "-C", temp], check=True)
            subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", ROOT / "patches/triton-mesa-vgpu-m1.patch"],
                           cwd=temp, check=True)
            Path(temp).rename(mesa)
    return fetch("vgpu3d-m1.zip", f"{RELEASE}/vgpu3d-m1.zip",
                 "d60e0e3a24eabc209c870c6072305db78b35a18c949682d9433775bc11098dba")


def package(baseline, config):
    now = datetime.now(timezone.utc)
    date = (now - timedelta(days=1)).strftime("%m/%d/%Y")
    version = f"1.0.{now:%y%j}.{int(now.timestamp()) % 86400 // 2}"
    inf = (ROOT / "src/kmd3d-inf/vgpu3d.inf").read_text()
    inf = re.sub(r"^DriverVer=.*", f"DriverVer={date},{version}", inf, flags=re.MULTILINE)
    if config == "release":
        inf = inf.replace('"DebugLevel",%REG_DWORD%,4', '"DebugLevel",%REG_DWORD%,2')
    replacements = {p.name: p for p in (OUT / "kmd3d/viogpu3d.sys", OUT / "kmd3d/viogpu3d.pdb",
                                         OUT / "umd3d/vgpu_d3d11.dll", OUT / "umd3d/vgpu_d3d11_32.dll",
                                         OUT / "triton-venus32-rel/vulkan_virtio32.dll")}
    output = OUT / f"vgpu3d-local-{config}.zip"
    with TemporaryDirectory(dir=OUT) as temp:
        staged = Path(temp) / output.name
        with ZipFile(baseline) as src, ZipFile(staged, "w", ZIP_DEFLATED) as dst:
            for member in src.namelist():
                name = member.removeprefix("vgpu3d/")
                if name in replacements:
                    dst.write(replacements.pop(name), member)
                elif name == "vgpu3d.inf":
                    dst.writestr(member, inf.replace("\n", "\r\n").encode())
                else:
                    with src.open(member) as source, dst.open(member, "w") as dest:
                        shutil.copyfileobj(source, dest)
        if replacements:
            raise ValueError(f"Missing baseline package entries: {list(replacements)}")
        staged.replace(output)
    print(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", choices=["debug", "release"], default="debug", nargs="?")
    args = parser.parse_args()
    baseline = prepare()
    subprocess.run([ROOT / "build/build_kmd3d.sh", args.config], check=True)
    for arch in ("64", "32"):
        subprocess.run([ROOT / "build/build_umd.sh", arch, "--driver-only"], check=True)
    subprocess.run([ROOT / "build/build_triton_venus.sh", "32"], env={**os.environ, "VGPU_RELEASE": "1"}, check=True)
    package(baseline, args.config)
