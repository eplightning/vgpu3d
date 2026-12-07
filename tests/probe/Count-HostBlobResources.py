#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import argparse
import os
import re
import time
from collections import Counter
from pathlib import Path


def sample_fds(pid):
    counts = Counter()
    for entry in Path(f"/proc/{pid}/fd").iterdir():
        try:
            target = os.readlink(entry)
        except FileNotFoundError:
            continue
        counts["all"] += 1
        if target.startswith(("anon_inode:[dmabuf]", "/dmabuf:")):
            counts["dmabuf"] += 1
    return counts["all"], counts["dmabuf"]


def main():
    parser = argparse.ArgumentParser(description="Sample QEMU fds and count blob commands in a text trace")
    parser.add_argument("qemu_pid", type=int)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--seconds", type=int, default=90)
    parser.add_argument("--renderer-pid", type=int)
    args = parser.parse_args()
    pids = [args.qemu_pid]
    if args.renderer_pid:
        pids.append(args.renderer_pid)
    for pid in pids:
        limits = Path(f"/proc/{pid}/limits").read_text()
        limit = next(line for line in limits.splitlines() if line.startswith("Max open files"))
        print(f"pid={pid} {limit}", flush=True)
    event = re.compile(r"\bvirtio_gpu_cmd_res_(create_blob|unref)\b[^\n]*?\bres (0x[0-9a-fA-F]+)")
    tracked = set()
    creates = unrefs = unknown_unrefs = 0
    started = time.monotonic()
    pending = ""
    print("epoch,blob_create_commands,matched_blob_unref_commands,other_unref_commands,"
          "tracked_blob_ids," + ",".join(f"fd_{pid},dmabuf_fd_{pid}" for pid in pids), flush=True)
    with args.trace.open(encoding="utf-8", errors="replace") as trace:
        while True:
            pending += trace.read()
            lines = pending.split("\n")
            pending = lines.pop()
            for line in lines:
                match = event.search(line)
                if not match:
                    continue
                operation, resource = match.groups()
                if operation == "create_blob":
                    creates += 1
                    tracked.add(int(resource, 16))
                elif int(resource, 16) in tracked:
                    tracked.remove(int(resource, 16))
                    unrefs += 1
                else:
                    unknown_unrefs += 1
            row = [f"{time.time():.3f}", creates, unrefs, unknown_unrefs, len(tracked)]
            for pid in pids:
                try:
                    row.extend(sample_fds(pid))
                except FileNotFoundError:
                    row.extend(("", ""))
            print(",".join(map(str, row)), flush=True)
            if time.monotonic() - started >= args.seconds:
                break
            time.sleep(0.25)


if __name__ == "__main__":
    main()
