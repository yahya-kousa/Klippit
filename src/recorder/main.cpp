#include "Replay.h"
#include "ReplayHotkey.h"
#include "Loopback.h"
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QTextStream>
#include <algorithm>

// Let FFmpeg negotiate D3D11 capture surfaces with the actual encoder and driver.
// A listed encoder can still fail to initialize on the selected display adapter.
static bool run(const QStringList &args, int timeoutMs, bool desktop = false)
{
    QProcess process;
    QProcess helper;
    if (!startCapture(process, args, desktop ? &helper : nullptr)) return false;
    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished();
        qWarning("FFmpeg exceeded the recording timeout.");
        return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        QTextStream(stderr) << "FFmpeg failed with exit code " << process.exitCode() << Qt::endl;
        return false;
    }
    if (!desktop) return true;
    if (helper.state() != QProcess::NotRunning && !helper.waitForFinished(1000) &&
        helper.state() != QProcess::NotRunning && helper.error() == QProcess::Timedout) {
        // The helper streams indefinitely. FFmpeg already finalized the timed recording.
        helper.kill();
        if (helper.waitForFinished()) return true;
        QTextStream(stderr) << "Could not stop desktop audio helper: " << helper.errorString() << Qt::endl;
        return false;
    }
    if (helper.exitStatus() != QProcess::NormalExit || helper.exitCode() != 0) {
        QTextStream(stderr) << "Desktop audio helper failed with exit code " << helper.exitCode() << Qt::endl;
        return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc == 2 && QByteArrayView(argv[1]) == "--internal-loopback") return streamLoopback();
    QCoreApplication app(argc, argv);
    QCommandLineParser cli;
    cli.setApplicationDescription("Record 15 seconds of one Windows display to a new MKV.");
    cli.addHelpOption();
    cli.addPositionalArgument("output.mkv", "New output file");
    cli.addOptions({
        {"save-hotkey", "Global save shortcut such as F13 or Ctrl+Shift+F9", "shortcut", defaultReplayHotkey},
        {"history", "Replay history in seconds (1-300)", "seconds", "15"},
        {"buffer-mib", "Encoded replay history memory limit (1-2048 MiB)", "MiB"},
        {"replay", "Keep recent encoded video in RAM (configurable shortcut saves, Ctrl+Shift+End or console Q stops)."},
        {"desktop-audio", "Capture the default Windows playback device."},
        {"mic", "Include this DirectShow microphone along with desktop audio.", "device"},
        {"mic-gain-db", "Boost the microphone by 0-30 dB.", "dB"},
        {"separate-mic", "Store desktop and microphone on separate tracks."},
        {"audio-device", "Capture sound from the named Windows DirectShow recording device.", "name"},
        {"encoder", "auto, h264_nvenc, h264_amf, or h264_qsv", "name", "auto"},
        {"display", "DXGI output index", "index", "0"},
        {"fps", "Capture rate in frames per second (1-240)", "fps", "60"},
        {"bitrate", "Target video bitrate in Mbit/s (1-500)", "mbps", "30"},
    });
    QCommandLineOption managed("managed");
    managed.setFlags(QCommandLineOption::HiddenFromHelp);
    cli.addOption(managed);
    cli.addOption({"benchmark", "Control replay via stdin for automated benchmarks."});
    cli.addOption({"trace-capture", "Report FFmpeg input timestamps and CFR counters on stderr."});
    cli.addOption({"benchmark-short-mic", "Request 10 ms DirectShow microphone packets during a replay benchmark."});
    cli.addOption({"benchmark-mic-offset", "Test a 300 ms microphone timestamp offset during a replay benchmark."});
    cli.addOption({"benchmark-legacy-mic", "Reproduce unaligned microphone timing for comparison."});
    cli.addOption({"benchmark-passthrough", "Preserve source video timestamps during a replay benchmark."});
    cli.process(app);
    const int history = cli.value("history").toInt();
    const int configuredMiB = cli.value("buffer-mib").toInt();
    const bool replay = cli.isSet("replay");
    if ((!replay && (cli.isSet("history") || cli.isSet("buffer-mib") || cli.isSet("save-hotkey") || cli.isSet(managed) || cli.isSet("benchmark"))) ||
        (cli.isSet("benchmark-passthrough") && !cli.isSet("benchmark")) ||
        (cli.isSet("benchmark-legacy-mic") && cli.isSet("benchmark-mic-offset")) ||
        ((cli.isSet("benchmark-short-mic") || cli.isSet("benchmark-mic-offset") || cli.isSet("benchmark-legacy-mic")) &&
         (!cli.isSet("benchmark") || !cli.isSet("mic"))) ||
        history < 1 || history > 300 ||
        (cli.isSet("buffer-mib") && (configuredMiB < 1 || configuredMiB > 2048)))
        cli.showHelp(2);

    const auto saveHotkey = cli.value("save-hotkey");
    if (replay && !parseReplayHotkey(saveHotkey)) {
        QTextStream(stderr) << "Invalid save hotkey: " << saveHotkey << Qt::endl;
        return 2;
    }

    const auto paths = cli.positionalArguments();
    const int fps = cli.value("fps").toInt();
    const int bitrate = cli.value("bitrate").toInt();
    bool validDisplay;
    const int display = cli.value("display").toInt(&validDisplay);
    if (paths.size() != 1 || !paths.first().endsWith(".mkv", Qt::CaseInsensitive) ||
        fps < 1 || fps > 240 || bitrate < 1 || bitrate > 500 || !validDisplay || display < 0)
        cli.showHelp(2);

    const bool mic = cli.isSet("mic");
    const bool desktop = cli.isSet("desktop-audio") || mic;
    const bool separate = cli.isSet("separate-mic");
    bool validMicGain = true;
    const int micGainDb = cli.isSet("mic-gain-db") ? cli.value("mic-gain-db").toInt(&validMicGain) : 0;
    if ((desktop && cli.isSet("audio-device")) || (mic && cli.value("mic").trimmed().isEmpty()) ||
        (separate && !mic) || (cli.isSet("mic-gain-db") && !mic) ||
        !validMicGain || micGainDb < 0 || micGainDb > 30) cli.showHelp(2);

    const QFileInfo output(paths.first());
    if (output.exists()) {
        qWarning("Choose a new output filename.");
        return 1;
    }
    QStringList candidates{"h264_nvenc", "h264_amf", "h264_qsv"};
    const QString requested = cli.value("encoder");
    if (requested != "auto") {
        if (!candidates.contains(requested)) cli.showHelp(2);
        candidates = {requested};
    }
    const QString capture = QString("ddagrab=output_idx=%1:framerate=%2:dup_frames=1")
                                .arg(display).arg(fps);
    const QStringList input{"-f", "lavfi",
                            "-i", capture};
    QString encoder;
    QStringList args;
    for (const auto &candidate : candidates) {
        args = QStringList{"-c:v", candidate, "-b:v", QString::number(bitrate) + "M",
                                  "-g", QString::number(fps)};
        if (cli.isSet("benchmark-passthrough")) {
            args << "-fps_mode:v" << "passthrough";
            // Preserve desktop capture timing between nominal frame ticks.
            if (candidate == "h264_nvenc") args << "-enc_time_base:v" << "demux";
        } else {
            args << "-fps_mode:v" << "cfr" << "-r:v" << QString::number(fps);
        }
        if (run(QStringList{"-nostdin", "-hide_banner", "-loglevel", "error"} + input + args + QStringList{"-frames:v", "1", "-f", "null", "-"}, 10000)) {
            encoder = candidate;
            break;
        }
    }
    if (encoder.isEmpty()) {
        qWarning("No tested encoder could capture this display. Check the display index, graphics driver and FFmpeg build.");
        return 1;
    }
    const QString audioDevice = cli.value("audio-device");
    QStringList inputs{"-nostdin", "-hide_banner", "-nostats", "-loglevel", desktop ? "info" : "error"};
    if (cli.isSet("trace-capture")) {
        inputs.last() = "repeat+info";
        inputs << "-debug_ts" << "-progress" << "pipe:2";
    }
    inputs += input;
    const bool syncMic = replay && mic && !cli.isSet("benchmark-legacy-mic") &&
                         !cli.isSet("benchmark-mic-offset");
    if (desktop || cli.isSet("audio-device")) {
        if (desktop) {
            // Give both audio inputs a common clock for FFmpeg's start-time comparison.
            if (syncMic) inputs << "-use_wallclock_as_timestamps" << "1";
            inputs << "-probesize" << "32" << "-ignore_length" << "1"
                   << "-f" << "wav" << "-i" << "pipe:0";
        } else {
            if (audioDevice.trimmed().isEmpty()) cli.showHelp(2);
            inputs << "-f" << "dshow" << "-i" << "audio=" + audioDevice;
        }
        if (mic) {
            // Diagnostic only: simulate a later mic start without changing packet size.
            if (cli.isSet("benchmark-mic-offset")) inputs << "-itsoffset" << "0.300";
            if (syncMic) inputs << "-use_wallclock_as_timestamps" << "1" << "-isync" << "1";
            inputs << "-f" << "dshow" << "-audio_buffer_size"
                   << (cli.isSet("benchmark-short-mic") ? "10" : "50")
                   << "-i" << "audio=" + cli.value("mic");
        }
        inputs << "-map" << "0:v:0";
        const auto micGainFilter = QStringLiteral("volume=%1dB").arg(micGainDb);
        if (mic && !separate && !replay) {
            const auto micFormat = QStringLiteral("[2:a]aformat=channel_layouts=stereo") +
                (micGainDb ? QStringLiteral(",") + micGainFilter : QString());
            inputs << "-filter_complex" << (QStringLiteral("[1:a]aformat=channel_layouts=stereo[d];") +
                      micFormat + QStringLiteral("[m];[d][m]amix=inputs=2:duration=first[mixed]"))
                   << "-map" << "[mixed]";
        } else {
            inputs << "-map" << "1:a:0";
            if (mic) inputs << "-map" << "2:a:0";
            if (syncMic) {
                // Keep the initial offset but pace subsequent audio by sample count.
                const QString clock = QStringLiteral("asetpts=STARTPTS+N/SR/TB");
                inputs << "-filter:a:0" << clock << "-filter:a:1"
                       << (micGainDb ? clock + "," + micGainFilter : clock);
            } else if (micGainDb) inputs << "-filter:a:1" << micGainFilter;
        }
        args << "-c:a" << "aac" << "-ar" << "48000" << "-ac" << "2" << "-b:a" << "192k";
    } else {
        args << "-an";
    }
    args = inputs + args;
    if (replay) {
        constexpr qint64 mib = 1024 * 1024;
        // Allow 25% headroom for audio, bitrate variation and GOP alignment.
        const qint64 estimate = (qint64(bitrate) * (history + 1) * 156250 + mib - 1) / mib;
        const qint64 limitMiB = cli.isSet("buffer-mib") ? configuredMiB : std::clamp<qint64>(estimate, 96, 2048);
        return recordReplay(args, output.absoluteFilePath(), desktop, history, limitMiB * mib, cli.isSet(managed), saveHotkey,
                            cli.isSet("benchmark"), mic && !separate);
    }
    QTemporaryDir staging(output.dir().filePath(".klippit-record-XXXXXX"));
    if (!staging.isValid()) {
        QTextStream(stderr) << "Cannot stage recording in " << output.absolutePath()
                            << ": " << staging.errorString() << Qt::endl;
        return 1;
    }
    const QString clip = staging.filePath("recording.mkv");
    QElapsedTimer timer;
    timer.start();
    if (!run(args + QStringList{"-t", "15", clip}, 45000, desktop)) return 1;
    QFile file(clip);
    if (!file.rename(output.absoluteFilePath())) {
        qWarning().noquote() << file.errorString();
        return 1;
    }
    const QJsonObject result{{"platform", QSysInfo::prettyProductName()}, {"file", output.absoluteFilePath()},
        {"desktop_audio", desktop}, {"mic", cli.value("mic")}, {"mic_gain_db", micGainDb}, {"separate_mic", separate},
        {"audio_device", audioDevice}, {"capture", capture}, {"encoder", encoder}, {"target_mbps", bitrate}, {"target_fps", fps},
        {"requested_seconds", 15}, {"record_and_finalize_ms", timer.elapsed()}};
    QTextStream(stdout) << QJsonDocument(result).toJson();
    return 0;
}
