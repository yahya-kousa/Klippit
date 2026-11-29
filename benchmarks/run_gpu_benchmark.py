"""Run frame-pacing comparisons on a Windows PC with a hardware capture encoder."""
import argparse
from contextlib import ExitStack, contextmanager
import hashlib
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import time
import uuid

from analyze_save_frames import analyze, describe, read_frames


@contextmanager
def launch(command, log_path, *, controls=False):
    # Close the controller pipe on failure too, so the recorder can finish its clips.
    with log_path.open("wb") as log:
        try:
            process = subprocess.Popen(
                [str(part) for part in command], stdout=log, stderr=subprocess.STDOUT,
                stdin=subprocess.PIPE if controls else subprocess.DEVNULL,
                creationflags=subprocess.CREATE_NO_WINDOW,
                env=dict(os.environ, QT_FORCE_STDERR_LOGGING="1"),
            )
        except OSError as exc:
            raise ValueError(f"Could not launch {command[0]} for {log_path.name}. {exc}") from exc
        try:
            yield process
        finally:
            if controls and not process.stdin.closed:
                try:
                    process.stdin.close()
                except BrokenPipeError:
                    pass
            if process.poll() is None:
                if controls:
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"],
                                       capture_output=True, timeout=10)
                if process.poll() is None:
                    process.kill()
                process.wait(timeout=10)


def check_running(process, name):
    if process.poll() is not None:
        raise ValueError(f"{name} exited early with code {process.returncode}. See its trial log.")


def wait_ready(process, log_path, marker, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        check_running(process, log_path.name)
        # Both readiness lines are flushed by their producer.
        with log_path.open(encoding="utf-8", errors="replace") as log:
            for line in log:
                if marker in line:
                    return line.strip()
        time.sleep(0.05)
    raise ValueError(f"Timed out waiting for {marker}. See {log_path}.")


def wait_until(deadline, scene, recorder=None):
    while time.monotonic() < deadline:
        check_running(scene, "GPU scene")
        if recorder:
            check_running(recorder, "Recorder")
        time.sleep(max(0, min(0.1, deadline - time.monotonic())))


def run_trial(args, directory, cap, executable):
    directory.mkdir()
    trace = directory / "frames.csv"
    scene_log = directory / "scene.log"
    recorder_log = directory / "recorder.log"
    presentmon_log = directory / "presentmon.log"
    scene_command = [args.scene, cap, args.steps]
    recorder_command = None
    if executable:
        recorder_command = [executable, "--replay", "--benchmark", "--encoder", args.encoder,
                            "--display", args.display, "--history", args.history, "--fps", args.capture_fps,
                            "--bitrate", args.bitrate, directory / "replay.mkv"]
        if args.desktop_audio:
            recorder_command.append("--desktop-audio")
    save_offsets = [args.seconds * fraction / 4 for fraction in (1, 2, 3)]
    with ExitStack() as processes:
        scene = processes.enter_context(launch(scene_command, scene_log))
        scene_info = wait_ready(scene, scene_log, "scene_ready ", 30)
        warmup_end = time.monotonic() + args.startup_budget + args.history
        recorder = None
        if recorder_command:
            recorder = processes.enter_context(launch(recorder_command, recorder_log, controls=True))
            wait_ready(recorder, recorder_log, '"event":"replay_ready"', args.startup_budget)
        wait_until(warmup_end, scene, recorder)
        presentmon_command = [args.presentmon, "--process_id", scene.pid, "--v2_metrics", "--qpc_time",
                              "--timed", args.seconds, "--terminate_after_timed", "--no_console_stats",
                              "--session_name", f"Klippit-{uuid.uuid4().hex}", "--output_file", trace]
        started = time.monotonic()
        presentmon = processes.enter_context(launch(presentmon_command, presentmon_log))
        for offset in save_offsets:
            wait_until(started + offset, scene, recorder)
            check_running(presentmon, "PresentMon")
            if recorder:
                recorder.stdin.write(b"save\n")
                recorder.stdin.flush()
        if presentmon.wait(timeout=args.seconds + 15):
            raise ValueError(f"PresentMon failed. See {presentmon_log}.")
        if "overflowed present events" in presentmon_log.read_text(encoding="utf-8", errors="replace").lower():
            raise ValueError(f"PresentMon lost events. See {presentmon_log}. "
                             "Retry with --mode capped --cap 240.")
        check_running(scene, "GPU scene")
        if recorder:
            check_running(recorder, "Recorder")
            recorder.stdin.close()
            if recorder.wait(timeout=15):
                raise ValueError(f"Recorder failed. See {recorder_log}.")

        (_, swap_chain), ticks = read_frames(trace, scene.pid, None)
        # Use the frequency of the same system-wide counter even in the recorder-off trial.
        frequency = qpc_frequency()
        result = {
            "scene": scene_info, "fps_cap": cap, "swap_chain": swap_chain,
            "commands": {"scene": list(map(str, scene_command)),
                         "recorder": list(map(str, recorder_command)) if recorder_command else None,
                         "presentmon": list(map(str, presentmon_command))},
            "frame_intervals": describe([(right - left) * 1000 / frequency
                                         for left, right in zip(ticks, ticks[1:])]),
        }
        if recorder:
            result["saves"] = analyze(trace, recorder_log, 2, scene.pid, swap_chain)
            if len(result["saves"]["saves"]) != len(save_offsets):
                raise ValueError(f"Expected {len(save_offsets)} saves with complete frame windows. See {recorder_log}.")
        (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        return result


def qpc_frequency():
    import ctypes
    frequency = ctypes.c_int64()
    if not ctypes.windll.kernel32.QueryPerformanceFrequency(ctypes.byref(frequency)):
        raise OSError("QueryPerformanceFrequency failed.")
    return frequency.value


def executable_hash(path):
    digest = hashlib.sha256()
    with path.open("rb") as executable:
        for block in iter(lambda: executable.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def summarize(rows):
    summary = {}
    for metric in ("median_ms", "p99_ms", "max_ms"):
        values = [row["frame_intervals"][metric] for row in rows]
        summary[metric] = {"median": statistics.median(values), "min": min(values), "max": max(values)}
    saves = [save for row in rows if "saves" in row for save in row["saves"]["saves"]
             if not save["other_save_in_window"]]
    for phase in ("before", "waiting_for_fragment", "snapshot_to_publication", "after"):
        values = [save[phase]["p99_ms"] for save in saves if save[phase]["frames"]]
        if values:
            summary[phase + "_p99_ms"] = {
                "median": statistics.median(values), "min": min(values), "max": max(values),
                "save_count": len(values),
            }
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="New output directory")
    parser.add_argument("--scene", type=Path, required=True, help="klippit-benchmark-scene.exe")
    parser.add_argument("--presentmon", type=Path, required=True, help="PresentMon console executable")
    parser.add_argument("--baseline", type=Path, required=True, help="Baseline klippit-record.exe")
    parser.add_argument("--candidate", type=Path, required=True, help="Candidate klippit-record.exe")
    parser.add_argument("--encoder", choices=["h264_nvenc", "h264_amf", "h264_qsv"], required=True)
    parser.add_argument("--desktop-audio", action="store_true")
    parser.add_argument("--display", type=int, default=0, help="DXGI output corresponding to the primary monitor")
    parser.add_argument("--capture-fps", type=int, default=60)
    parser.add_argument("--bitrate", type=int, default=30, help="Capture target in Mbit/s")
    parser.add_argument("--history", type=int, default=15, help="Replay history in seconds")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--seconds", type=int, default=32, help="PresentMon seconds per trial, at least 24")
    parser.add_argument("--startup-budget", type=int, default=15, help="Recorder start allowance in seconds")
    parser.add_argument("--cap", type=int, default=60)
    parser.add_argument("--steps", type=int, default=24, help="Shader work per pixel")
    parser.add_argument("--mode", choices=["both", "capped", "uncapped"], default="both")
    args = parser.parse_args()
    if platform.system() != "Windows":
        parser.error("The GPU benchmark requires an interactive Windows desktop.")
    if not (args.repeats > 0 and args.seconds >= 24 and args.startup_budget > 0 and
            1 <= args.cap <= 1000 and 1 <= args.steps <= 256 and 1 <= args.history <= 300 and
            1 <= args.capture_fps <= 240 and 1 <= args.bitrate <= 500 and args.display >= 0):
        parser.error("Invalid repeat count, timing, FPS, capture settings, or shader step count.")
    try:
        for name in ("scene", "presentmon", "baseline", "candidate"):
            path = getattr(args, name).resolve(strict=True)
            if not path.is_file():
                raise ValueError(f"{name} must point to an executable file.")
            setattr(args, name, path)
        for recorder in {args.baseline, args.candidate}:
            help_text = subprocess.check_output([str(recorder), "--help"], text=True,
                                                errors="replace", timeout=10)
            if "--benchmark" not in help_text:
                raise ValueError(f"{recorder} needs a build with --benchmark and save QPC timestamps.")
        conditions = [("off", None), ("baseline", args.baseline), ("candidate", args.candidate)]
        caps = {"both": [args.cap, 0], "capped": [args.cap], "uncapped": [0]}[args.mode]
        root = args.output.resolve()
        root.mkdir(parents=True, exist_ok=False)
        metadata = {"platform": platform.platform(), "settings": vars(args),
                    "ffmpeg_version": subprocess.check_output(
                        ["ffmpeg", "-version"], text=True, errors="replace", timeout=10).splitlines()[0],
                    "sha256": {name: executable_hash(getattr(args, name))
                               for name in ("scene", "presentmon", "baseline", "candidate")}}
        (root / "run.json").write_text(json.dumps(metadata, indent=2, default=str) + "\n", encoding="utf-8")
        report = {}
        for cap in caps:
            trials = {name: [] for name, _ in conditions}
            for repeat in range(args.repeats):
                rotate = repeat % len(conditions)
                for name, executable in conditions[rotate:] + conditions[:rotate]:
                    directory = root / f"cap-{cap}-{repeat + 1:02d}-{name}"
                    print(f"Running {directory.name}", flush=True)
                    trials[name].append(run_trial(args, directory, cap, executable))
            report[f"cap_{cap}"] = {name: summarize(rows) for name, rows in trials.items()}
            (root / "summary.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Report saved to {root / 'summary.json'}")
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
