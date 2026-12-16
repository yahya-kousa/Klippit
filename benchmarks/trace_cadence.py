"""Compare replay input timing with and without a microphone on Windows."""
import argparse
import statistics
import json
import math
from pathlib import Path
import re
import subprocess
import tempfile
import time


def summarize(log):
    streams = {}
    for index, pts in re.findall(r"demuxer -> .*?ist_index:(\d+):0 .*?pkt_pts_time:([\d.eE+-]+)", log):
        streams.setdefault(index, []).append(float(pts))
    result = {}
    offset = re.search(r"Adjusted ts offset for Input #2 by (-?\d+) us to sync with Input #1", log)
    if offset:
        result["mic_offset_ms"] = int(offset[1]) / 1000
    for index, times in streams.items():
        gaps = sorted(1000 * (b-a) for a, b in zip(times, times[1:]))
        if gaps:
            result[{"0": "video", "1": "desktop", "2": "mic"}[index]] = {
                "packets": len(times), "p99_ms": round(gaps[math.ceil(.99*len(gaps))-1], 2),
                "max_ms": round(gaps[-1], 2),
                "median_ms": round(gaps[len(gaps)//2], 2)}
            if index == "0":
                steady = [t for t in times if 2 <= t-times[0] < 22]
                if times[-1]-times[0] >= 22:
                    result["video"]["input_fps_seconds_2_to_22"] = len(steady)/20
                if times[-1]-times[0] >= 60:
                    result["video"]["last_20s_input_fps"] = sum(0 < times[-1]-t <= 20 for t in times)/20
    # Estimate sample clock drift against packet arrival time. Median windows
    # reduce delivery jitter. This cannot measure acoustic or playback sync.
    if "mic_offset_ms" in result:
        for index, name in (("1", "desktop"), ("2", "mic")):
            packets = re.findall(rf"demuxer -> .*?ist_index:{index}:0 .*?pkt_pts_time:([\d.eE+-]+).*?duration_time:([\d.eE+-]+)", log)
            if len(packets) != len(streams.get(index, [])) or not packets:
                continue
            elapsed = 0
            errors = []
            for pts, duration in packets:
                errors.append(elapsed - (float(pts) - streams[index][0]))
                elapsed += float(duration)
            if elapsed >= 60:
                n = len(errors)//10
                result[name]["estimated_clock_drift_ms"] = round(1000 * (
                    statistics.median(errors[-n:]) - statistics.median(errors[:n])), 2)
    for key in ("frame", "dup_frames", "drop_frames"):
        values = re.findall(rf"^{key}=\s*(\d+)", log, re.M)
        if values:
            result[key] = int(values[-1])
    return result


def run(folder, recorder, name, mic, flag, soak=False):
    saves = (25, 300) if soak else (25,)
    print(f"Recording {name} for {saves[-1]} seconds", flush=True)
    path = folder / (name + ".log")
    args = [recorder, "--benchmark", "--replay", "--trace-capture", "--history", "20",
            "--encoder", "h264_nvenc", "--fps", "60", "--bitrate", "30",
            *([flag] if flag else []),
            *(["--benchmark-legacy-mic"] if flag == "--benchmark-short-mic" else []),
            *(["--mic", mic, "--mic-gain-db", "12"] if mic else ["--desktop-audio"]),
            folder / (name + ".mkv")]
    with path.open("wb") as log, subprocess.Popen(args, stdin=subprocess.PIPE,
                                                 stdout=log, stderr=log) as proc:
        try:
            start = time.monotonic()
            for deadline in saves:
                try:
                    proc.wait(timeout=max(0, start + deadline - time.monotonic()))
                    raise RuntimeError(f"Recorder exited early. See {path}")
                except subprocess.TimeoutExpired:
                    proc.stdin.write(b"save\n")
                    proc.stdin.flush()
            time.sleep(2)
            proc.stdin.close()
            proc.wait(timeout=30)
        finally:
            if proc.poll() is None:
                proc.kill()
    data = path.read_text(errors="replace")
    report = summarize(data)
    if mic and not flag and "mic_offset_ms" not in report:
        raise RuntimeError(f"Could not verify the automatic microphone offset. See {path}")
    if proc.returncode or data.count('"clip_saved"') != len(saves) or not {"video", "desktop", "dup_frames"} <= report.keys() or (mic and "mic" not in report):
        raise RuntimeError(f"Incomplete capture. See {path}")
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mic", required=True)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--compare-legacy", action="store_true", help="Compare unaligned and default mic timing")
    modes.add_argument("--soak", action="store_true",
                       help="Run automatic sync for five minutes, saving at 25 and 300 seconds")
    modes.add_argument("--compare-sync", action="store_true",
                       help="Compare the fixed 300 ms offset against automatic audio alignment")
    modes.add_argument("--compare-buffers", action="store_true",
                        help="Compare 50 ms and 10 ms microphone requests instead of desktop versus mic")
    modes.add_argument("--compare-offset", action="store_true",
                       help="Compare normal mic timing against a diagnostic +300 ms shift")
    parser.add_argument("--recorder", type=Path, default=Path("build-x64/klippit-record.exe"))
    options = parser.parse_args()
    folder = Path(tempfile.mkdtemp(prefix="klippit-cadence-"))
    print(f"Logs and recordings in {folder}. Switch to gameplay in 8 seconds.", flush=True)
    time.sleep(8)
    baseline = ("mic-legacy", options.mic, "--benchmark-legacy-mic")
    if options.compare_legacy:
        cases = [baseline, ("mic-auto", options.mic, None)]
    elif options.soak:
        cases = [("mic-auto", options.mic, None)]
    elif options.compare_sync:
        cases = [("mic-offset", options.mic, "--benchmark-mic-offset"),
                 ("mic-auto", options.mic, None)]
    elif options.compare_offset:
        cases = [baseline, ("mic-offset", options.mic, "--benchmark-mic-offset")]
    elif options.compare_buffers:
        cases = [("mic-50ms", options.mic, "--benchmark-legacy-mic"), ("mic-10ms", options.mic, "--benchmark-short-mic")]
    else:
        cases = [("desktop", None, None), ("mic-auto", options.mic, None)]
    reports = {}
    for name, device, flag in cases:
        reports[name] = run(folder, options.recorder.resolve(), name, device, flag, options.soak)
        (folder / "summary.json").write_text(json.dumps(reports, indent=2))
    output = json.dumps(reports, indent=2)
    print(output)
