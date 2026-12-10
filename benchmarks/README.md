# Recording benchmark

The first recorder experiment captures 15 seconds of a Windows display at its native resolution, with one H.264 encode and video only. Use a 2560×1440 display mode for a 1440p run. The recorder uses FFmpeg's Desktop Duplication filter and probes a real frame with each candidate hardware encoder until one works. A build that lists an encoder still needs a compatible display adapter and driver. [FFmpeg Desktop Duplication documentation](https://ffmpeg.org/ffmpeg-filters.html#ddagrab)

From the configured Windows build described in the project README, run these commands in PowerShell. Put Qt's runtime DLLs and a Windows FFmpeg build with ddagrab on PATH. Choose a fresh output filename for each trial. The entire selected monitor will be recorded.

```powershell
cmake --build build --target klippit-record
.\build\klippit-record.exe --display 0 --fps 60 --bitrate 30 trial-01.mkv > trial-01-run.json
python benchmarks/inspect_clip.py trial-01.mkv --fps 60 > trial-01-clip.json
```

Auto selection tries h264_nvenc, h264_amf, and h264_qsv. Use `--encoder` to pin a candidate across runs. A failed probe prints FFmpeg's diagnostic. The command fails if every candidate fails. The run JSON records the chosen encoder, settings, platform, and elapsed time from launching the recording process through finalizing the file. It excludes the one-frame probe. Open the result in Klippit and check motion, colors, and a trim before accepting that configuration.

## Comparing recorders

1. Record the Klippit commit, competing app version, FFmpeg version, OS, CPU, GPU and driver, display mode, game settings, FPS cap, and power mode. Choose a repeatable replay segment. Match resolution, codec, target FPS, bitrate, audio settings and recording mode as closely as each tool permits. Document mismatches, including comparing instant replay with continuous capture.
2. Warm up the replay. Run the same segment with recording off, Klippit on, and the competing recorder on. Use at least five runs per condition, rotate their order, and analyze the same time window. Keep the game in the foreground. For the CLI, start it on a delay so switching windows stays outside the measured interval.
3. Capture **game** frame times with PresentMon targeting the game process for every condition, including the baseline. Keep the raw CSVs. Compare median and 99th-percentile frame times per run, then report the median and range across runs. For memory comparisons, sample the recorder and its worker processes, including FFmpeg, at a fixed interval and record the memory counter and sampling rate. [PresentMon](https://github.com/GameTechDev/PresentMon)
4. After each trial, run the clip inspector on the saved media from either recorder. It decodes the first video stream and reports frame count, presentation timestamp intervals, and how often a gap exceeded 1.5 target frame periods. A fixed-rate recorder can repeat images while producing perfectly spaced timestamps. These counts describe the saved file and cannot establish dropped game frames or unique captured images.
5. Keep the raw reports with the hardware and workload notes. For a public or résumé claim, give the measured value, comparison baseline, units, trial count, and test configuration. Disk recording here measures continuous capture. Rolling-buffer save latency needs a later experiment once that feature exists.

To compare replay timing modes, quit any running replay and pass the same freshly built recorder as both `--baseline` and `--candidate` to `run_gpu_benchmark.py`. Add `--baseline-passthrough --resources`. The candidate uses the recorder's default constant frame rate. Install `psutil` for resource sampling. The run saves one-second recorder process-tree CPU and working-set samples, Windows GPU engine counters, frame timings, clip sizes and save latencies. Brief save-process activity can fall between samples. GPU percentages describe the busiest engine of each reported type, averaged across samples.

## RAM replay mode (experimental)

Build the updated Windows recorder and run it from the project directory:

```powershell
cmake --build build-x64 --target klippit-record
.\build-x64\klippit-record.exe --replay --display 0 --fps 60 --bitrate 30 replay-01.mkv
```

Choose a fresh filename. With the game in the foreground, press **Ctrl+Shift+F9** to save and **Ctrl+Shift+End** to stop. Alternatively, focus the recorder terminal and press **Q** (no Enter needed). Later saves receive timestamped filenames. The console reports elapsed milliseconds from the save request through publication. Saves publish sequentially. A press during an active write can queue the next clip once a new video fragment is available. Presses waiting for the same fragment coalesce into one save. After an accepted save, the next clip starts at the next available keyframe or at the beginning of the retained window, whichever is later.

Use `--history 60` for roughly one minute of replay. History defaults to 15 seconds. The default byte cap is estimated from target bitrate and history, with headroom for bitrate variation. Use `--buffer-mib` to set an explicit cap. The history can be shorter when the cap is reached. Active and queued save snapshots share a separate budget of the same size. The recorder reports when that budget prevents another save. The recorder also writes newline-delimited JSON save events to stdout, with the published file path on `clip_saved`.

FFmpeg encodes continuously and sends keyframe-aligned fragments through a pipe. Klippit retains the configured history plus keyframe alignment, subject to the encoded-history cap. A save includes the fragment in progress when you pressed the key, so publication can wait about one keyframe interval. Only requested saves are written to disk. A second FFmpeg process stream-copies the snapshot to MKV. Snapshot data, incoming fragments, process buffers and encoder memory are additional to the history cap.

For a hardware smoke test, play for 30 seconds, save during motion, keep playing, and save again five seconds later. Check both clips in the trimmer and record save latency and peak memory including both FFmpeg processes. The automated replay_buffer test checks time and byte eviction and consecutive decoded frames on synthetic input.

## Measure a RAM replay session

Install the benchmark-only Python dependency with `py -3 -m pip install psutil`. From the Windows project folder run:

```powershell
py -3 benchmarks/measure_replay.py "$env:TEMP/klippit-replay-run-01"
```

Use a new directory for each run. The default command uses the existing build-x64 recorder and pins NVENC at 60 fps and 30 Mbit/s. Select another supported encoder with --encoder. Warm up for 30 seconds, save five times at least five seconds apart with Ctrl+Shift+F9, then stop with Ctrl+Shift+End. Keep the game in the foreground and record the scene, resolution, GPU and driver alongside the reports.

summary.json contains each successful request-to-file-publication latency, its median, and sampled working-set peaks in bytes. Divide by 1,048,576 for MiB. memory.csv retains per-process samples for the recorder and its children. The sampler targets 100 ms and can miss brief peaks. Shared pages may be counted across processes. Per-save windows are estimated from receipt of the completion message and the recorder's own elapsed time. A null peak means no sample fell in that window. recorder.log retains the timing messages. This run measures recorder memory and save latency; use the separate PresentMon procedure for game frame times.

For a full-history save baseline, add `--history 60 --desktop-audio` and allow at least 65 seconds of motion before each save. Consecutive saves exclude footage already saved. In recorder.log, each clip_saved event includes fragment_bytes, peak_writer_queue_bytes (logical pending bytes reported by Qt), enqueue_ns (time spent submitting the header and fragments), and snapshot_to_publish_ms (from availability of the requested fragment through publication, including any queued save ahead of it). Use recorder_pid from summary.json to isolate the recorder in memory.csv.

## Game audio trial on Windows

Use `--desktop-audio` to capture whatever plays through the default Windows output, including other apps routed there. Select the game's playback device as the default before starting. For desktop plus microphone, list the recording devices and substitute the exact microphone name below.

```powershell
ffmpeg -hide_banner -list_devices true -f dshow -i dummy
$mic = 'Microphone (USB PnP Audio Device)'
.\build-x64\klippit-record.exe --replay --mic "$mic" mixed.mkv
```

Speak and trigger a visible game sound. After at least 15 seconds, save with **Ctrl+Shift+F9** and stop with **Ctrl+Shift+End**. Open the clip in Klippit. Both sounds should play together. Repeat with the editing layout and a fresh filename.

```powershell
.\build-x64\klippit-record.exe --replay --mic "$mic" --separate-mic separate.mkv
ffprobe -v error -select_streams a -show_entries stream=index,codec_name,sample_rate,channels -of compact separate.mkv
```

Expect two stereo, 48 kHz AAC streams in the second file. Switch audio tracks in a player to check desktop first and mic second. Trim and reopen an export. Listen for sync near both ends, then repeat after several minutes to check drift. Restart capture after changing the playback device. Wearing headphones and turning off microphone monitoring helps keep the two sources isolated.

The benchmark runner accepts the same sound options. Record the endpoints, layout, and whether the mic was active for each run. Each track targets 192 kbit/s. Omitting audio options records video only. The existing `--audio-device` option still captures a single DirectShow recording device.

## Measure desktop audio sync on Windows

Generate a 20-second reference with simultaneous white flashes and 1 kHz tones. Use the same capture settings as the affected run, keep the mic quiet, and play the reference fullscreen on the captured display through the default playback device. Start the recorder first. From another PowerShell window run:

```powershell
py -3 benchmarks/check_av_sync.py make "$env:TEMP\klippit-sync.mkv"
ffplay -fs -autoexit "$env:TEMP\klippit-sync.mkv"
```

Save during the black interval immediately after the fourth flash (about 15 seconds into playback). Stop the recorder after the save completes. Inspect the saved replay with `py -3 benchmarks/check_av_sync.py inspect sync-test.mkv`. Positive offsets mean the tone follows the flash. The audio detector uses 10 ms windows and the flash is sampled at the capture frame rate. This measures the entire playback and capture path for the desktop soundtrack. Separate microphone timing needs an independent reference.

Generate the reference once and reuse it for later captures. Keep the saved replay until inspection succeeds. The analyzer matches at least three common cues by their spacing and reports only those pairs. If the sequence is ambiguous, it prints the detected onset times for diagnosis.

To test whether desktop audio and video acquire different time origins during startup, run `check_capture_start.py early REFERENCE OUTPUT.mkv` and then `check_capture_start.py video-first REFERENCE OTHER.mkv` with Python. This Windows diagnostic uses display 0, 60 fps, 30 Mbit/s H.264 NVENC and the recorder's desktop loopback helper. Each run plays the reference and reports sync automatically. Compare the signed offsets between these two runs. The printed video-input announcement time includes FFmpeg initialization and probing.

## Idle desktop audio helper

With one tray replay buffer active, select desktop audio only, leave the default playback device idle, and let capture settle for ten seconds. From the project directory in Windows Command Prompt, run:

```bat
py -3 benchmarks\measure_loopback.py > "%TEMP%\klippit-loopback-polling.json"
```

The five-minute measurement attaches to the existing helper by process name and command-line role. It reads cumulative CPU and context-switch counters twice. A value of 1 under cpu_percent_of_one_core means 1% of one logical CPU. Context switches include pipe and scheduler activity and cannot isolate Sleep calls. Record the playback device, power mode and whether a remote session was active alongside the report. Keep these conditions the same for comparisons. This measures the helper process only. Audio continuity and sync require a separate capture test.

## Measure game frame times around a replay save

On Windows, run the replay benchmark above and start a PresentMon console capture in a second terminal. Use the actual game executable name and save several clips during a repeatable scene. Leave a few seconds on both sides of each save and let the final save finish before leaving the game.

~~~powershell
.\PresentMon.exe --process_name Overwatch.exe --v2_metrics --qpc_time --timed 60 --terminate_after_timed --output_file "$env:TEMP\game-frames.csv"
py -3 benchmarks/analyze_save_frames.py "$env:TEMP\game-frames.csv" "$env:TEMP\klippit-replay-run-01\recorder.log"
~~~

PresentMon and the recorder use the same Windows performance counter on the same machine. Use a recorder built with the save timestamps and capture both files in the same session. If the game writes multiple swap chains, select its main one with --pid and --swap-chain. Keep frame generation off for this test. See [PresentMon console options](https://github.com/GameTechDev/PresentMon/blob/main/README-ConsoleApplication.md).

The analyzer reports the median, p99, maximum and count of intervals between successive game CPU frame starts, in milliseconds. It shows the lead-up to the save, the wait for a complete replay fragment, the time from snapshot creation until the clip file is published, and the period after publication. The last period can include clip queue and notification work. Each interval belongs to the window where it ends. Increase --window for longer before and after samples and space saves far enough apart to avoid overlapping windows. The report flags windows that intersect another successful save and counts saves outside the trace. Keep any failed saves in the raw logs and exclude their affected windows from comparisons. Compare repeated runs with matching workloads and settings.

## Automated GPU scene benchmark

This benchmark opens an animated Direct3D 11 scene on the primary Windows monitor. It runs that scene with recording off, with a baseline recorder, and with a candidate recorder. The sequence rotates across repetitions. Each capture trial warms up a replay history, records game-style frame starts with PresentMon, requests three saves over the recorder's control pipe, and waits for the recorder to stop. Nothing needs to be typed while it runs. Keep the desktop unlocked and leave the scene unobstructed. Close other active screen recorders before the run.

Build the scene and recorder from a Windows developer terminal with the project's Qt kit on PATH.

~~~powershell
cmake --build build-x64 --config Release --target klippit-benchmark-scene klippit-record
~~~

Use a new output directory, the standalone x64 PresentMon console executable from the [release assets](https://github.com/GameTechDev/PresentMon/releases), two recorder builds, and the hardware encoder used on this PC. Run the PresentMon executable with `--help` to check that it lists `--qpc_time` and `--v2_metrics` before starting the benchmark. Both recorder builds need the benchmark control option and the save timestamps. For an older performance baseline, build that revision with the same benchmark instrumentation applied. With a multi-config CMake generator, add the configuration subdirectory to the executable paths.

~~~powershell
py -3 benchmarks/run_gpu_benchmark.py "$env:TEMP\klippit-gpu-01" --scene ".\build-x64\klippit-benchmark-scene.exe" --presentmon "C:\tools\PresentMon.exe" --baseline "C:\builds\baseline\klippit-record.exe" --candidate ".\build-x64\klippit-record.exe" --encoder h264_nvenc
~~~

Both the capped and uncapped modes run by default. Start with --mode capped --repeats 1 for a short smoke test. Use --desktop-audio when comparing audio-enabled builds. The scene is silent, so that option measures the desktop audio path during silence. Use --display if the primary display maps to a different DXGI output. Check the first saved clip shows the benchmark scene. The scene's movement follows elapsed time and its shader uses a fixed number of steps per pixel. Increase --steps if the uncapped scene has spare GPU headroom. Windows composition and driver settings can still limit presentation rate. See [DXGI presentation behavior](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/variable-refresh-rate-displays).

Keep summary.json and the individual trial directories. Each contains the raw PresentMon CSV, process logs, and, for capture trials, the replay clips and an event-aligned frame-time report. Use the same display resolution, power mode, encoder and capture options across comparisons. This scene exercises real GPU rendering and recording. Its frame times describe this workload and machine. A separate game run can check how results carry over to gameplay.
