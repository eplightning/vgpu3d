#!/usr/bin/env python3
"""Join guest ring samples to timestamped QEMU traces by fence ID."""

import argparse
import csv
import re
import statistics
from datetime import datetime, timezone
from decimal import Decimal
from pathlib import Path

TRACE_LINE = re.compile(r"^(\w+) (-?\d+(?:\.\d+)?) pid=\d+ (.*)$")
TRACE_NUMBER = re.compile(r"\b(\w+)[= ](0x[0-9a-fA-F]+|\d+)\b")
LOG_LINE = re.compile(r"^(\d{4}-\d{2}-\d{2}T[\d:.]+Z) (virtio_gpu_\w+) (.*)$")
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)


def host_timings(path):
    time = Decimal(0)
    last_submit = None
    submissions = {}
    replies = {}
    duplicates = set()

    for line in path.read_text().splitlines():
        match = TRACE_LINE.match(line)
        if match:
            name, delta_us, arguments = match.groups()
            time += Decimal(delta_us)
        else:
            match = LOG_LINE.match(line)
            if not match:
                continue
            timestamp, name, arguments = match.groups()
            offset = datetime.fromisoformat(timestamp.replace("Z", "+00:00")) - EPOCH
            time = (offset.days * 86400 + offset.seconds) * 1000000 + offset.microseconds
        fields = {key: int(value, 0) for key, value in TRACE_NUMBER.findall(arguments)}
        if name == "virtio_gpu_cmd_ctx_submit":
            last_submit = (fields.get("ctx"), fields.get("size"), time)
        elif name == "virtio_gpu_fence_ctrl" and "fence" in fields:
            fence = fields["fence"]
            if fence in submissions:
                duplicates.add(fence)
            submissions[fence] = (time, last_submit if fields.get("type") == 0x207 else None)
            last_submit = None
        elif name == "virtio_gpu_fence_resp" and "fence" in fields:
            fence = fields["fence"]
            if fence in replies:
                duplicates.add(fence)
            replies[fence] = time
    return submissions, replies, duplicates


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host_trace", type=Path, help="timestamped QEMU log or decoded simpletrace text")
    parser.add_argument("guest_samples", nargs="+", type=Path, help="ring-samples.csv files")
    args = parser.parse_args()

    submits, replies, duplicates = host_timings(args.host_trace)
    guest_us = []
    host_us = []
    count = 0
    print("fence        ctx  ring  guest_publish_to_reply_us  host_fence_to_reply_us  host_submit_to_reply_us")
    for path in args.guest_samples:
        with path.open(encoding="utf-8-sig", newline="") as stream:
            for row in csv.DictReader(stream):
                count += 1
                fence = int(row["fence"], 0)
                if fence in duplicates or fence not in submits or fence not in replies:
                    continue
                control_time, submit = submits[fence]
                response = replies[fence]
                if response < control_time:
                    continue

                duration = float(response - control_time)
                guest = int(row["publish_to_reply"]) * 1e6 / int(row["frequency"])
                host_us.append(duration)
                guest_us.append(guest)
                total = "-"
                key = (int(row["context"]), int(row["payload_size"]))
                if submit and submit[:2] == key and submit[2] <= control_time:
                    total = f"{float(response - submit[2]):.1f}"
                print(f"{row['fence']:<12} {row['context']:>4} {row['ring']:>5} "
                      f"{guest:>24.1f} {duration:>22.1f} {total:>23}")

    if not guest_us:
        parser.exit(1, "No matching fence samples. Use QEMU and guest captures from the same VM run.\n")
    print(f"Matched {len(guest_us)}/{count} samples")
    print(f"Median guest publication to reply {statistics.median(guest_us):.1f} us, "
          f"QEMU fence registration to reply {statistics.median(host_us):.1f} us")


if __name__ == "__main__":
    main()
