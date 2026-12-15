#include "ReplayBuffer.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>
#include <QTimer>
#include <QUuid>
#include <QTemporaryDir>
#include <QtEndian>
#include <algorithm>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {
constexpr qint64 writerQueueLimit = 512 * 1024;

#ifdef Q_OS_WIN
qint64 performanceCounter()
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}
#endif

// Video is mapped first. Use the first traf (video clock) for each keyframe-aligned fragment.
std::optional<qint64> decodeTime(QByteArrayView boxes)
{
    while (boxes.size() >= 8) {
        const auto size = qFromBigEndian<quint32>(boxes.data());
        if (size < 8 || size > boxes.size()) break;
        const auto type = boxes.sliced(4, 4);
        const auto body = boxes.sliced(8, size - 8);
        if (type == "traf") return decodeTime(body);
        if (type == "tfdt" && body.size() >= 8) {
            if (body[0] == 0) return qFromBigEndian<quint32>(body.data() + 4);
            if (body[0] == 1 && body.size() >= 12)
                return qFromBigEndian<quint64>(body.data() + 4);
        }
        boxes = boxes.sliced(size);
    }
    return {};
}

} // namespace

Replay::Replay(QString path, qint64 maxHistoryBytes, int historySeconds, ClipQueue clipQueue,
               bool mixAudioOnSave)
    : queue(std::move(clipQueue)), firstPath(std::move(path)), byteLimit(maxHistoryBytes),
      historyTicks(historySeconds * replayTimescale), mixAudioOnSave(mixAudioOnSave)
{
    QObject::connect(&writer, &QProcess::bytesWritten, &writer, [this] { feedWriter(); });
    QObject::connect(&writer, &QProcess::errorOccurred, &writer, [this](QProcess::ProcessError error) {
        if (error == QProcess::WriteError && !saves.empty()) {
            saves.front().inputComplete = false;
            writer.kill();
        }
    });
}

bool Replay::ingest(QIODevice &input)
{
    while (input.bytesAvailable() > 0) {
        const bool readingHeader = boxBytes < headerSize;
        if (readingHeader) {
            const auto read = input.read(boxHeader + boxBytes, headerSize - boxBytes);
            if (read <= 0) return read == 0;
            boxBytes += read;
            if (boxBytes < headerSize) continue;
        }

        const auto size = qFromBigEndian<quint32>(boxHeader);
        if (size < headerSize || size > 96 * 1024 * 1024) return false;
        const QByteArrayView type(boxHeader + 4, 4);
        QByteArray *output = nullptr;
        if (type == "ftyp" || type == "moov") output = &header;
        if (type == "moof" || type == "mdat") output = &fragment;

        if (readingHeader && output) {
            if ((type == "moof" && start) || (type == "mdat" && !start)) return false;
            if (output == &fragment && fragment.size() + size > byteLimit) {
                qWarning("One encoded fragment exceeded the replay memory limit.");
                return false;
            }
            output->reserve(output->size() + size);
            output->append(boxHeader, headerSize);
            output->resize(output->size() + size - headerSize);
        }

        const qint64 remaining = size - boxBytes;
        if (remaining > 0) {
            const auto count = std::min(remaining, input.bytesAvailable());
            if (!count) break;
            const auto read = output
                ? input.read(output->data() + output->size() - remaining, count)
                : input.skip(count);
            if (read <= 0) return read == 0;
            boxBytes += read;
            if (boxBytes < size) continue;
        }

        boxBytes = 0;
        if (type == "moof") {
            start = decodeTime(QByteArrayView(fragment).sliced(headerSize));
            if (!start) return false;
        } else if (type == "mdat") {
            used += fragment.size();
            ring.push_back({*start, std::exchange(fragment, {})});
            start.reset();
            while (used > byteLimit || (ring.size() > 1 &&
                   ring.back().start - ring[1].start >= historyTicks)) {
                used -= ring.front().data.size();
                ring.pop_front();
            }
            if (waitingForFragment()) queueSave();
        }
    }
    return true;
}

void Replay::report(const char *event, const QString &detail)
{
    const QJsonObject message{{"event", QString::fromLatin1(event)}, {"detail", detail}};
    QTextStream(stdout) << QJsonDocument(message).toJson(QJsonDocument::Compact) << Qt::endl;
}

void Replay::request(const QString &folder, const QString &app)
{
    if (waitingForFragment()) {
        report("clip_coalesced", QStringLiteral("Wait for the next video fragment before saving again."));
        return;
    }
    requestedFolder = folder;
    requestedApp = app;
    requestTimer.start();
#ifdef Q_OS_WIN
    requestQpc = performanceCounter();
#endif
}

void Replay::queueSave()
{
    Save snapshot;
    snapshot.readyTimer.start();
#ifdef Q_OS_WIN
    snapshot.requestQpc = requestQpc;
    snapshot.snapshotQpc = performanceCounter();
#endif
    snapshot.folder = requestedFolder;
    snapshot.app = requestedApp;
    snapshot.timer = requestTimer;
    requestTimer.invalidate();
    auto first = ring.begin();
    const qint64 availableTicks = ring.back().start - ring.front().start;
    if (availableTicks < historyTicks && !previousBoundary)
        qInfo() << "Replay history available before the final fragment:"
                << double(availableTicks) / replayTimescale << "seconds.";

    // Start at the first complete GOP after the previous clip's final GOP.
    // Fragment boundaries keep compressed video decodable without overlap.
    while (first != ring.end() && previousBoundary && first->start <= *previousBoundary)
        ++first;
    for (auto fragment = first; fragment != ring.end(); ++fragment) {
        snapshot.fragments.append(fragment->data);
        snapshot.bytes += fragment->data.size();
    }
    if (snapshot.fragments.isEmpty()) {
        report("clip_coalesced", QStringLiteral("No new video fragment is available."));
        return;
    }
    if (snapshot.bytes > byteLimit - saveBytes) {
        report("clip_rejected", QStringLiteral("Save queue memory limit reached. Try again after the current save."));
        return;
    }
    snapshot.firstFragment = first->start;
    snapshot.lastFragment = ring.back().start;
    previousBoundary = snapshot.lastFragment;
    saveBytes += snapshot.bytes;
    saves.push_back(std::move(snapshot));
    if (saves.size() == 1) writeNext();
}

void Replay::finishSave(bool success, const QString &path)
{
    const auto &snapshot = saves.front();
    if (success) {
#ifdef Q_OS_WIN
        const auto publishedQpc = performanceCounter();
#endif
        publishedBoundary = snapshot.lastFragment;
        // Only published fragments are ineligible for a retry.
        while (!ring.empty() && ring.front().start <= *publishedBoundary) {
            used -= ring.front().data.size();
            ring.pop_front();
        }
        const auto elapsed = snapshot.timer.elapsed();
        const auto readyToPublished = snapshot.readyTimer.elapsed();
        const bool queued = queue.add(path);
        if (!queued) qWarning() << "Clip saved, but could not add it to Clips to Trim:" << path;
        qInfo() << "Saved" << path << "in" << elapsed << "ms";
        QJsonObject message{{"event", "clip_saved"}, {"path", path}, {"app", snapshot.app}, {"elapsed_ms", elapsed},
                                  {"snapshot_to_publish_ms", readyToPublished}, {"fragment_bytes", snapshot.bytes},
                                  {"peak_writer_queue_bytes", snapshot.peakWriterBytes}, {"enqueue_ns", snapshot.enqueueNs},
                                  {"queued", queued}, {"first_fragment_ms", snapshot.firstFragment / 90},
                                  {"last_fragment_ms", snapshot.lastFragment / 90}};
#ifdef Q_OS_WIN
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        message.insert("request_qpc", snapshot.requestQpc);
        message.insert("snapshot_qpc", snapshot.snapshotQpc);
        message.insert("published_qpc", publishedQpc);
        message.insert("qpc_frequency", qint64(frequency.QuadPart));
#endif
        QTextStream(stdout) << QJsonDocument(message).toJson(QJsonDocument::Compact) << Qt::endl;
    } else {
        qWarning() << "Save failed" << path;
        report("clip_failed", path);
        // When no later range depends on this boundary, a new press can
        // recover the failed range while its fragments still remain in RAM.
        if (saves.size() == 1) previousBoundary = publishedBoundary;
    }
    saveBytes -= snapshot.bytes;
    saves.pop_front();
    if (!saves.empty()) QTimer::singleShot(0, &writer, [this]{ writeNext(); });
}

void Replay::writeNext()
{
    const QFileInfo first(firstPath);
    QDir destination = first.dir();
    const auto &folder = saves.front().folder;
    if (!folder.isEmpty() && (!destination.mkpath(folder) || !destination.cd(folder))) {
        finishSave(false, first.dir().filePath(folder));
        return;
    }
    QString path = destination.filePath(first.fileName());
    if (filenames++ || QFileInfo::exists(path)) {
        path = destination.filePath(first.completeBaseName() + "-" +
            QDateTime::currentDateTimeUtc().toString("yyyyMMdd-hhmmss-zzz") + "-" +
            QUuid::createUuid().toString(QUuid::Id128).left(8) + ".mkv");
    }
    QTemporaryDir stage(destination.filePath(".klippit-save-XXXXXX"));
    if (!stage.isValid()) {
        finishSave(false, path);
        return;
    }
    const QString temp = stage.filePath("clip.mkv");
    const QString dir = stage.path();
    const auto connection = QObject::connect(&writer, &QProcess::finished, &writer,
        [this, path, temp, dir](int code, QProcess::ExitStatus status){
            const bool published = saves.front().inputComplete && status == QProcess::NormalExit && code == 0 && QFile::rename(temp, path);
            if (!published) QFile::remove(temp);
            QDir().rmdir(dir);
            finishSave(published, path);
        }, Qt::SingleShotConnection);
    writer.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    QStringList args{"-nostdin", "-v", "error", "-f", "mp4", "-i", "pipe:0", "-map", "0:v:0"};
    if (mixAudioOnSave) {
        // Replay fragments can begin at different timestamps on each audio track.
        args << "-filter_complex"
             << "[0:a:0]aresample=48000:async=1:first_pts=0[desktop];"
                "[0:a:1]aresample=48000:async=1:first_pts=0[mic];"
                "[desktop][mic]amix=inputs=2:duration=first[mixed]"
             << "-map" << "[mixed]" << "-c:v" << "copy" << "-c:a" << "aac" << "-b:a" << "192k";
    } else {
        args << "-map" << "0:a?" << "-c" << "copy";
    }
    writer.start("ffmpeg", args << temp);
    if (!writer.waitForStarted()) {
        QObject::disconnect(connection);
        QDir().rmdir(dir);
        qWarning() << writer.errorString();
        finishSave(false, path);
        return;
    }
    stage.setAutoRemove(false);
    // QByteArray shares the initialization segment with the recorder until either changes.
    saves.front().fragments.prepend(header);
    feedWriter();
}

void Replay::feedWriter()
{
    if (saves.empty() || writer.state() != QProcess::Running) return;
    auto &save = saves.front();
    if (save.inputComplete || save.fragments.isEmpty()) return;

    QElapsedTimer timer;
    timer.start();
    while (save.nextPart < save.fragments.size()) {
        const QByteArray &part = save.fragments.at(save.nextPart);
        const qint64 remaining = part.size() - save.partOffset;
        if (remaining > 0) {
            const qint64 capacity = writerQueueLimit - writer.bytesToWrite();
            if (capacity <= 0) break;
            const qint64 written = writer.write(part.constData() + save.partOffset, qMin(capacity, remaining));
            if (written <= 0) {
                writer.kill();
                return;
            }
            save.partOffset += written;
            save.peakWriterBytes = qMax(save.peakWriterBytes, writer.bytesToWrite());
            if (save.partOffset < part.size()) continue;
        }
        ++save.nextPart;
        save.partOffset = 0;
    }
    save.enqueueNs += timer.nsecsElapsed();
    if (save.nextPart == save.fragments.size()) {
        save.inputComplete = true;
        writer.closeWriteChannel();
    }
}
