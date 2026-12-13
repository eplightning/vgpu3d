"""Check linked x64 KMD images for pageable ISR and inline IRQL hazards.

Run with a .sys and its matching .pdb alongside it. This checks direct calls
and imports, not arbitrary indirect calls or the runtime IRQL of each DDI.
"""
import argparse
from pathlib import Path
import re
import subprocess


def llvm(tool, *args):
    return subprocess.check_output(["llvm-" + tool, *args], text=True)


def check(image):
    headers = llvm("readobj", "--file-headers", "--coff-imports", image)
    if "IMAGE_FILE_MACHINE_AMD64" not in headers:
        raise ValueError("Expected x64 PE image")
    base = int(re.search(r"ImageBase: (0x\w+)", headers)[1], 16)
    imports = {}
    for line in headers.splitlines():
        if "ImportAddressTableRVA:" in line:
            entry = base + int(line.split()[-1], 16)
        elif "Symbol: " in line:
            imports[entry] = line.split()[1]
            entry += 8
    if "KeAcquireSpinLockRaiseToDpc" not in imports.values():
        raise ValueError("Missing expected spin-lock import")

    sections = llvm("objdump", "-h", image)
    text = int(re.search(r"\s+\.text\s+\w+\s+(\w+)", sections)[1], 16)
    symbols = llvm("pdbutil", "dump", "-publics", image.with_suffix(".pdb"))
    functions = re.findall(r"`([^`]+)`\s+flags = function, addr = (\d+):(\d+)", symbols)
    helpers = {}
    seen = set()
    issues = []
    for name, section, offset in functions:
        if name.startswith(("?VioGpu3DInterruptRoutine@", "?InterruptRoutine@VioGpuAdapter@",
                            "?VioGpu3DDpcRoutine@", "?DpcRoutine@VioGpuAdapter@")):
            seen.add(name.split("@")[0])
            if int(section) != 1:
                issues.append("outside .text: " + name)
        if int(section) == 1 and re.match(r"\?(?:Unl|L)ock(?:Queue)?@VioGpu", name):
            helpers[text + int(offset)] = name
    if len(seen) != 4:
        raise ValueError("Missing expected driver symbols")

    # An inline helper inherits its caller's section. The return address of
    # a raising call must stay resident even when its caller entered at PASSIVE.
    page = llvm("objdump", "-d", "--section=PAGE", image)
    for line in page.splitlines():
        indirect = re.search(r"# 0x([0-9a-f]+)", line)
        direct = re.search(r"\b(?:callq|jmp)\s+0x([0-9a-f]+)", line)
        target = helpers.get(int(direct[1], 16)) if direct else None
        if indirect:
            symbol = imports.get(int(indirect[1], 16), "")
            if re.search(r"RaiseIrql|LowerIrql|(?:Acquire|Release).*SpinLock", symbol):
                target = symbol
        if target:
            address = "0x" + line.split(":")[0].strip()
            stack = llvm("symbolizer", "--obj=" + str(image), address).strip()
            issues.append(f"{address} {target}\n{stack}")
    print(f"{image}: {len(issues)} pageable hazards")
    for issue in issues:
        print(issue)
    return bool(issues)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    raise SystemExit(check(parser.parse_args().image))
