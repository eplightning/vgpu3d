#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Summarize a Run-SharedTextureCost capture."""
import csv
import math
import re
import statistics
import sys
from collections import defaultdict
from pathlib import Path


def read_csv(path):
    with path.open(newline="", encoding="utf-8-sig") as stream:
        yield from csv.DictReader(stream)


def metric(rows, field):
    values = []
    for row in rows:
        try:
            value = float(row.get(field) or "nan")
        except ValueError:
            continue
        if math.isfinite(value) and value > 0:
            values.append(value)
    return values


def distribution(values):
    if not values:
        return "n/a"
    ordered = sorted(values)
    return "/".join(f"{ordered[math.ceil(len(ordered) * p) - 1]:.2f}"
                    for p in (.5, .95, .99))


def report(folder):
    summary = (folder / "summary.txt").read_text(encoding="utf-8-sig")
    dwm = int(re.search(r"\bDwmPid=(\d+)", summary)[1])
    frequency = int(re.search(r"\bQpcFrequency=(\d+)", summary)[1])
    runs = list(read_csv(folder / "samples.csv"))
    measurements = defaultdict(list)
    for row in read_csv(folder / "presents.csv"):
        qpc = int(row["CPUStartQPC"])
        pid = int(row["ProcessID"])
        for run in runs:
            if pid not in (int(run["ProcessID"]), dwm):
                continue
            if int(run["StartQpc"]) <= qpc < int(run["EndQpc"]):
                key = (run["Workload"], run["Run"], pid)
                measurements[key].append(row)

    medians = defaultdict(list)
    print("Frame and display percentiles are p50/p95/p99 in milliseconds.")
    for run in runs:
        scenario = run["Workload"]
        mode = run["Mode"]
        sequence = run["Run"]
        state = run["Validation"]
        duration = (int(run["EndQpc"]) - int(run["StartQpc"])) / frequency
        for pid, name in ((int(run["ProcessID"]), "app"), (dwm, "dwm")):
            rows = measurements[scenario, sequence, pid]
            chained = defaultdict(list)
            for row in rows:
                chained[row["SwapChainAddress"]].append(row)
            dominant = max(chained.values(), key=len, default=[])
            frame_ms = metric(dominant, "FrameTime") or metric(dominant, "MsBetweenPresents")
            gpu_ms = metric(dominant, "GPUBusy") or metric(dominant, "MsGPUBusy")
            display_ms = metric(dominant, "DisplayedTime") or metric(dominant, "MsBetweenDisplayChange")
            latency_ms = metric(dominant, "DisplayLatency") or metric(dominant, "MsUntilDisplayed")
            count = len(dominant)
            fps = count / duration
            print(f"{scenario} {mode} run {sequence} {name}: {fps:.2f} fps, "
                  f"frame {distribution(frame_ms)}, GPU busy {distribution(gpu_ms)}, "
                  f"display duration {distribution(display_ms)}, display latency {distribution(latency_ms)}, "
                  f"n={count}, {state}")
            if count and state in ("DirectPresent", "VerifiedProcessTree"):
                medians[scenario, mode, name].append(fps)

    for scenario, _, name in sorted({(scenario, "comparison", name) for scenario, _, name in medians}):
        off = medians[scenario, "off", name]
        on = medians[scenario, "on", name]
        if len(off) >= 2 and len(on) >= 2:
            first, second = statistics.median(off), statistics.median(on)
            change = (second / first - 1) * 100
            print(f"{scenario} {name}: median off {first:.2f} fps [{min(off):.2f}, {max(off):.2f}], "
                  f"on {second:.2f} fps [{min(on):.2f}, {max(on):.2f}], change {change:+.2f}%")
        else:
            print(f"{scenario} {name}: incomplete comparison ({len(off)} off, {len(on)} on)")


if __name__ == "__main__":
    report(Path(sys.argv[1]))
