"""Compare game frame intervals before, during, and after successful replay saves."""
import argparse
from bisect import bisect_left
import csv
import json
import math
from pathlib import Path
import statistics


def read_saves(log):
    saves = []
    with log.open(encoding="utf-8-sig") as source:
        for line in source:
            # measure_replay.py prefixes each recorder line with its receipt time.
            start = line.find("{")
            if start < 0:
                continue
            try:
                event = json.loads(line[start:])
            except json.JSONDecodeError:
                continue
            if isinstance(event, dict) and event.get("event") == "clip_saved":
                saves.append(event)
    if not saves:
        raise ValueError("No successful clip_saved events in the recorder log.")
    fields = ("request_qpc", "snapshot_qpc", "published_qpc", "qpc_frequency")
    if any(any(type(event.get(field)) is not int for field in fields) for event in saves):
        raise ValueError("Use a Windows recorder build that logs save QPC timestamps.")
    frequency = saves[0]["qpc_frequency"]
    if frequency <= 0 or any(
        event["qpc_frequency"] != frequency
        or not 0 < event["request_qpc"] <= event["snapshot_qpc"] <= event["published_qpc"]
        for event in saves
    ):
        raise ValueError("Invalid or inconsistent save timestamps.")
    return frequency, sorted(saves, key=lambda event: event["request_qpc"])


def read_frames(trace, pid, swap_chain):
    streams = {}
    with trace.open(encoding="utf-8-sig", newline="") as source:
        rows = csv.DictReader(source)
        required = {"ProcessID", "SwapChainAddress", "CPUStartQPC"}
        if not required.issubset(rows.fieldnames or ()):
            raise ValueError("Capture PresentMon with --v2_metrics --qpc_time.")
        for row in rows:
            key = (row["ProcessID"], (row["SwapChainAddress"] or "").lower())
            if (pid is None or key[0] == str(pid)) and (swap_chain is None or key[1] == swap_chain):
                streams.setdefault(key, []).append(int(row["CPUStartQPC"]))
    if len(streams) != 1:
        raise ValueError(f"Select one game process and swap chain with --pid and --swap-chain. Found {list(streams)}.")
    key, ticks = next(iter(streams.items()))
    ticks.sort()
    if len(ticks) < 2 or any(right <= left for left, right in zip(ticks, ticks[1:])):
        raise ValueError("Need at least two distinct CPU start timestamps on the selected swap chain.")
    return key, ticks


def describe(values):
    if not values:
        return {"frames": 0}
    ordered = sorted(values)
    return {"frames": len(ordered), "median_ms": statistics.median(ordered),
            "p99_ms": ordered[math.ceil(0.99 * len(ordered)) - 1],
            "max_ms": ordered[-1]}


def analyze(trace, log, window, pid=None, swap_chain=None):
    frequency, saves = read_saves(log)
    (pid, swap_chain), ticks = read_frames(trace, pid, swap_chain)
    intervals = [(right - left) * 1000 / frequency for left, right in zip(ticks, ticks[1:])]
    pad = round(window * frequency)
    results = []
    for event in saves:
        request = event["request_qpc"]
        snapshot = event["snapshot_qpc"]
        published = event["published_qpc"]
        start, end = request - pad, published + pad
        if start < ticks[0] or end > ticks[-1]:
            continue

        def stats(left, right):
            # Attribute each interval to the CPU start timestamp that ends it.
            first = bisect_left(ticks, left, lo=1)
            last = bisect_left(ticks, right, lo=1)
            return describe(intervals[first - 1:last - 1])

        results.append({
            "path": event.get("path"),
            "request_qpc": request,
            "request_to_snapshot_ms": (snapshot - request) * 1000 / frequency,
            "snapshot_to_publish_ms": (published - snapshot) * 1000 / frequency,
            "other_save_in_window": any(
                other is not event and other["request_qpc"] < end and other["published_qpc"] >= start
                for other in saves
            ),
            "before": stats(start, request),
            "waiting_for_fragment": stats(request, snapshot),
            "snapshot_to_publication": stats(snapshot, published),
            "after": stats(published, end),
        })
    if not results:
        raise ValueError("PresentMon did not cover a complete save and its surrounding windows.")
    return {"pid": int(pid), "swap_chain": swap_chain, "window_seconds": window,
            "qpc_frequency": frequency, "skipped_outside_trace": len(saves) - len(results),
            "saves": results}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path, help="PresentMon CSV with CPUStartQPC")
    parser.add_argument("log", type=Path, help="Recorder output or measure_replay.py recorder.log")
    parser.add_argument("--window", type=float, default=2, help="Seconds before and after each save")
    parser.add_argument("--pid", type=int)
    parser.add_argument("--swap-chain", type=str.lower)
    args = parser.parse_args()
    if not math.isfinite(args.window) or args.window <= 0:
        parser.error("--window must be finite and positive.")
    try:
        print(json.dumps(analyze(args.trace, args.log, args.window, args.pid, args.swap_chain), indent=2))
    except (OSError, ValueError, TypeError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
