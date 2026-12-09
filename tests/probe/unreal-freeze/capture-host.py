#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import argparse
import datetime
import os
import re
import selectors
import subprocess
import time
from pathlib import Path

MATCH = re.compile(
    r"virgl|vrend|\bvkr\b|virtio.gpu|egl.*(error|fail)|illegal command|"
    r"PIPE_RESOURCE_SET_TYPE|nvrm|\bxid\b|gpu.*(hang|reset|fault)|amdgpu.*(error|timeout)",
    re.IGNORECASE,
)


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="milliseconds")


def main():
    parser = argparse.ArgumentParser(description="Record QEMU and host GPU errors with UTC timestamps")
    parser.add_argument("--qemu-log", type=Path, help="Existing file receiving QEMU stderr")
    parser.add_argument("--seconds", type=int, default=240)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")
    output = args.output or Path(
        datetime.datetime.now().strftime("vgpu-unreal-freeze-host-%Y%m%d-%H%M%S-%f")
    )
    output.mkdir()
    commands = {"journal": ["journalctl", "-f", "-n", "0", "-o", "short-iso-precise", "--no-pager"]}
    if args.qemu_log:
        commands["qemu"] = ["tail", "-n", "0", "-F", "--", str(args.qemu_log)]
    processes = {}
    pending = {}
    total = 0
    with selectors.DefaultSelector() as selector, (output / "host-gpu.txt").open("w", buffering=1) as log:
        print(f"{utc_now()} capture started, sources={','.join(commands)}", file=log)
        try:
            for name, command in commands.items():
                try:
                    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                except OSError as error:
                    print(f"{utc_now()} [{name}] {error}", file=log)
                    continue
                processes[name] = process
                pending[name] = b""
                selector.register(process.stdout, selectors.EVENT_READ, name)

            if not processes:
                raise SystemExit("Could not start either host log source.")
            print(f"Host capture armed in {output.resolve()}. Press Ctrl+C after reproducing.", flush=True)
            deadline = time.monotonic() + args.seconds
            while selector.get_map() and time.monotonic() < deadline:
                for key, _ in selector.select(min(1.0, max(0.0, deadline - time.monotonic()))):
                    chunk = os.read(key.fd, 65536)
                    name = key.data
                    if not chunk:
                        selector.unregister(key.fileobj)
                        continue
                    lines = (pending[name] + chunk).split(b"\n")
                    pending[name] = lines.pop()
                    for line in lines:
                        message = line.decode(errors="replace")
                        if MATCH.search(message) or "permission" in message.lower():
                            print(f"{utc_now()} [{name}] {message}", file=log)
                            total += 1
        except KeyboardInterrupt:
            pass
        finally:
            for process in processes.values():
                if process.poll() is None:
                    process.terminate()
                process.wait()
                process.stdout.close()
            print(f"{utc_now()} capture finished, matching lines={total}", file=log)
    print(f"Save {output.resolve()} with the Windows results.")


if __name__ == "__main__":
    main()
