#include "Editor.h"
#include "AppStyle.h"
#include "SaveFolders.h"
#ifdef Q_OS_WIN
#include "ReplaySettings.h"
#endif
#include "Timeline.h"
#include <QtWidgets>
#include <QVideoWidget>
#include <QVideoSink>
#include <QVideoFrame>
#include <QScopeGuard>
#include <algorithm>
#include <utility>
#include "TrimRange.h"

// Preserve Qt's familiar silhouettes while giving each state the workspace foreground.
static QIcon workspaceIcon(QStyle::StandardPixmap symbol, bool filled = false)
{
    const QIcon source = QApplication::style()->standardIcon(symbol);
    QIcon result;
    for (const int size : {16, 24, 32, 48, 64, 96}) {
        for (const auto mode : {QIcon::Normal, QIcon::Disabled}) {
            QPixmap image(size, size);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            painter.setRenderHint(QPainter::Antialiasing);
            const auto group = mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active;
            const auto role = filled && mode == QIcon::Normal ? QPalette::HighlightedText : QPalette::ButtonText;
            const QColor ink = QApplication::palette().color(group, role);
            painter.scale(size / 24.0, size / 24.0);
            painter.setPen(Qt::NoPen);
            painter.setBrush(ink);
            switch (symbol) {
            case QStyle::SP_DirIcon:
            case QStyle::SP_DialogOpenButton:
                painter.drawRoundedRect(QRectF(2, 6, 20, 15), 2, 2);
                painter.drawRoundedRect(QRectF(2, 3, 9, 7), 2, 2);
                break;
            case QStyle::SP_BrowserReload:
                painter.setPen(QPen(ink, 2.3, Qt::SolidLine, Qt::RoundCap));
                painter.setBrush(Qt::NoBrush);
                painter.drawArc(QRectF(3, 3, 18, 18), 205*16, 290*16);
                painter.setPen(Qt::NoPen);
                painter.setBrush(ink);
                painter.drawPolygon(QPolygonF{{1,5},{8,8},{2,12}});
                painter.drawPolygon(QPolygonF{{10,8},{16,12},{10,16}});
                break;
            case QStyle::SP_MediaPlay:
                painter.drawPolygon(QPolygonF{{5,2},{22,12},{5,22}});
                break;
            case QStyle::SP_MediaStop:
                painter.drawRoundedRect(QRectF(3,3,18,18),2,2);
                break;
            case QStyle::SP_FileDialogDetailedView:
                for (const int y : {5,11,17}) {
                    painter.drawEllipse(QRectF(2,y,3,3));
                    painter.drawRoundedRect(QRectF(8,y,14,3),1,1);
                }
                break;
            case QStyle::SP_TrashIcon:
                painter.drawRoundedRect(QRectF(4,5,16,2),1,1);
                painter.drawRoundedRect(QRectF(9,2,6,2),1,1);
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(ink,2));
                painter.drawRoundedRect(QRectF(6,9,12,12),2,2);
                break;
            case QStyle::SP_DialogSaveButton:
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(ink,2.2,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
                painter.drawPolyline(QPolygonF{{3,15},{3,21},{21,21},{21,15}});
                painter.drawLine(QPointF(12,15),QPointF(12,3));
                painter.drawPolyline(QPolygonF{{7,8},{12,3},{17,8}});
                break;
            default:
                painter.setRenderHint(QPainter::SmoothPixmapTransform);
                painter.drawPixmap(QRect(1,1,22,22),source.pixmap(size,size));
                painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
                painter.fillRect(QRect(0,0,24,24),ink);
            }
            painter.end();
            result.addPixmap(image, mode);
        }
    }
    return result;
}

// Utility windows size their controls from their own available space.
static void styleWorkspace(QWidget *page, int availableWidth)
{
    const int pt = std::clamp(availableWidth / 130 + 5, 10, 14);
    if (page->property("workspacePointSize").toInt() == pt) return;
    page->setProperty("workspacePointSize", pt);
    page->setStyleSheet(QStringLiteral(
        "QWidget { font-size: %1pt; }"
        "QLabel[heading=section] { font-size: %2pt; font-weight: 650; }"
        "QPushButton,QToolButton { padding: %3px %4px; }"
        "QTreeView::item { padding: %3px 5px; }"
        "QHeaderView::section { padding: %3px 5px; }")
        .arg(pt).arg(pt + 4).arg(pt/2).arg(pt));
    const QSize iconSize(pt + 6, pt + 6);
    for (auto *button : page->findChildren<QAbstractButton *>()) button->setIconSize(iconSize);
    for (auto *view : page->findChildren<QAbstractItemView *>()) view->setIconSize(iconSize);
}

class FilenameLabel : public QLabel {
public:
    using QLabel::QLabel;
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setPen(palette().windowText().color());
        painter.drawText(contentsRect(), Qt::AlignLeft | Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideMiddle, contentsRect().width()));
    }
};

class WorkspaceDialog : public QDialog {
public:
    using QDialog::QDialog;
protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QDialog::resizeEvent(event);
        styleWorkspace(this, width());
        if (auto *sidebar = findChild<QListWidget *>("settingsSections"))
            sidebar->setFixedWidth(sidebar->sizeHintForColumn(0) + 24);
    }
};

class FrameCanvas : public QWidget {
public:
    QImage image;
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.fillRect(rect(), Qt::black);
        const auto size = image.size().scaled(this->size(), Qt::KeepAspectRatio);
        const QRect area(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawImage(area, image);
    }
};

void Editor::leaveCachedPreview()
{
    requestedFrame.reset();
    stepFrames.clear();
    if (previewStack->currentWidget() == frameCanvas) {
        player.setPosition(playheadUs() / 1000);
        previewStack->setCurrentIndex(0);
        frameCanvas->image = {};
    }
}

static QString timestamp(qint64 ms)
{
    return QString("%1:%2.%3").arg(ms / 60000)
        .arg(ms / 1000 % 60, 2, 10, QChar('0')).arg(ms % 1000, 3, 10, QChar('0'));
}

qint64 Editor::playheadUs() const
{
    return steppedFrameUs.value_or(player.position() * 1000);
}

void Editor::clearFrameStep()
{
    reverseStepTimer.stop();
    reverseStepTime.invalidate();
    if (forwardPlaying) player.pause();
    if (pendingStep && status->text() == "Finding nearby frames…") status->clear();
    pendingStep = 0;
    heldDirection = 0;
    repeatingStep = forwardPlaying = false;
    leaveCachedPreview();
    steppedFrameUs.reset();
}

void Editor::refresh()
{
    auto cut = losslessRange(keysUs, startUs, endUs);
    markers->setBounds(int(startUs / 1000), int(endUs / 1000));
    times->setText(QString("%1     Requested  %2     Out  %3     Lossless start  %4")
        .arg(timestamp(playheadUs() / 1000), timestamp(startUs / 1000), timestamp(endUs / 1000),
             cut ? timestamp(qRound64(cut->startUs / 1000.0)) : QString("—")));
}

void Editor::open()
{
    if (exporter.isBusy()) return;
    QSettings settings("Klippit", "Klippit");
    const auto folderKey = QStringLiteral("editor/lastOpenFolder");
    QString folder = settings.value(folderKey).toString();
    if (!QFileInfo(folder).isDir() && !source.isEmpty())
        folder = QFileInfo(source).absolutePath();
    const auto file = QFileDialog::getOpenFileName(this, "Open replay", QFileInfo(folder).isDir() ? folder : QString(),
        "Video (*.mp4 *.mkv *.mov);;All files (*)");
    if (file.isEmpty()) return;
    settings.setValue(folderKey, QFileInfo(file).absolutePath());
    openFile(file);
}

void Editor::openFile(const QString &file)
{
    clearFrameStep();
    if (frameProbe.state() != QProcess::NotRunning) {
        frameProbe.kill();
        frameProbe.waitForFinished();
    }
    frameTimesUs.clear();
    frameWindowCenterUs.reset();
    mediaOriginUs = 0;
    player.stop();
    source = file;
    if (probe.state() != QProcess::NotRunning) {
        probe.kill();
        probe.waitForFinished();
    }
    if (probe.isOpen()) probe.readAllStandardOutput();
    keysUs.clear();
    markers->load(file, keysUs);
    videoPacketTimesUs.clear();
    edited = previewing = false;
    startUs = endUs = 0;
    timeline->setRange(0, 0);
    updateQueueActions();
    resumeEditing->setEnabled(!file.isEmpty());
    closeClipButton->setVisible(!file.isEmpty());
    if (file.isEmpty()) {
        player.setSource({});
        title->setText("Open a replay");
        title->setToolTip({});
        refresh();
        return;
    }
    pages->setCurrentWidget(editPage);
    title->setText(QFileInfo(file).fileName());
    title->setToolTip(file);
    status->clear();
    status->setText("Finding keyframes…");
    probe.start("ffprobe", {"-v", "error", "-select_streams", "v:0", "-show_packets",
        "-show_entries", "format=start_time:packet=pts_time,flags", "-of", "json", source});
    player.setSource(QUrl::fromLocalFile(file));
    endUs = player.duration() * 1000;
    timeline->setRange(0, int(player.duration()));
    player.setPosition(0);
    refresh();
}

void Editor::updateQueueActions()
{
    queueEntry.reset();
    if (!source.isEmpty()) {
        const ClipQueue queue;
        for (bool completed : {false, true}) {
            for (const auto &entry : queue.entries(completed)) {
                if (QFileInfo(entry.path) == QFileInfo(source)) {
                    queueEntry = entry;
                    clipCompleted = completed;
                    break;
                }
            }
            if (queueEntry) break;
        }
    }
    markDoneButton->setVisible(queueEntry.has_value() && !clipCompleted);
    trashButton->setVisible(QFileInfo(source).isFile());
}

void Editor::markDone()
{
    if (!queueEntry || exporter.isBusy()) return;
    const bool changed = ClipQueue().setCompleted(*queueEntry, true);
    updateQueueActions();
    status->setText(changed ? "Marked done. You can keep the original or move it to the trash."
                            : "Could not mark this clip done. Check Clips to Trim.");
}

void Editor::trashClips(QList<ClipQueue::Entry> clips, bool completed, QWidget *parent)
{
    if (clips.isEmpty() || exporter.isBusy()) return;
    QStringList paths;
    for (const auto &entry : clips) paths.append(QDir::toNativeSeparators(entry.path));
    const QString prompt = clips.size() == 1
        ? tr("Move this video file to the trash?\n%1").arg(paths.first())
        : tr("Move %1 selected original replays to the trash?").arg(clips.size());
    QMessageBox confirm(QMessageBox::Question, tr("Move to trash?"), prompt,
                        QMessageBox::Yes | QMessageBox::Cancel, parent);
    confirm.setTextFormat(Qt::PlainText);
    confirm.setInformativeText("Exported trims will be kept.");
    if (clips.size() > 1) confirm.setDetailedText(paths.join('\n'));
    confirm.setDefaultButton(QMessageBox::Cancel);
    if (confirm.exec() != QMessageBox::Yes) return;

    const ClipQueue queue;
    QStringList errors;
    for (const auto &entry : clips) {
        if (!QFileInfo(entry.path).isFile()) {
            errors.append(tr("%1 could not be found as a file.").arg(entry.path));
            continue;
        }
        const bool isOpen = !source.isEmpty() && QFileInfo(entry.path) == QFileInfo(source);
        if (isOpen) openFile({}); // Release player and probe handles before moving the file.
        QFile original(entry.path);
        if (!original.moveToTrash()) {
            if (isOpen) openFile(entry.path);
            errors.append(entry.path + " — " + original.errorString());
        } else if (!entry.id.isEmpty() && !queue.removeEntry(entry, completed)) {
            errors.append(entry.path + " — moved to trash, but the queue entry could not be removed.");
        } else if (isOpen) {
            status->setText(tr("Video moved to the trash."));
        }
    }
    if (!errors.isEmpty()) QMessageBox::warning(parent, "Some clips need attention", errors.join('\n'));
}

void Editor::showClipQueue()
{
    if (exporter.isBusy()) return;

    const ClipQueue queue;
    if (!queue.ensureDirectory()) {
        status->setText("Could not open the Clips to Trim folder.");
        return;
    }
    WorkspaceDialog dialog(this);
    dialog.setWindowTitle("Clips to Trim");
    dialog.resize(740, 440);
    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(20, 18, 20, 18);
    layout->setSpacing(12);
    auto *queueHeader = new QHBoxLayout;
    auto *queueHeading = new QLabel(tr("Clips to Trim"));
    queueHeading->setProperty("heading", "section");
    queueHeader->addWidget(queueHeading);
    queueHeader->addStretch();
    auto *filters = new QTabBar;
    filters->setDrawBase(false);
    filters->addTab(tr("Pending"));
    filters->addTab(tr("Completed"));
    auto *list = new QTreeWidget;
    list->setRootIsDecorated(false);
    list->setUniformRowHeights(true);
    list->header()->setStretchLastSection(false);
    list->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    list->setHeaderLabels({tr("Replay file"), tr("Folder"), tr("Saved")});
    list->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    auto *message = new QLabel;
    message->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    message->setWordWrap(true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    auto *openClip = buttons->addButton("Open Clip", QDialogButtonBox::AcceptRole);
    auto *changeState = buttons->addButton("Mark Done", QDialogButtonBox::ActionRole);
    auto *trash = buttons->addButton("Trash original…", QDialogButtonBox::ActionRole);
    auto *remove = buttons->addButton("Remove from queue", QDialogButtonBox::ActionRole);
    trash->setIcon(workspaceIcon(QStyle::SP_TrashIcon));
    changeState->setIcon(workspaceIcon(QStyle::SP_DialogApplyButton));
    remove->setToolTip("Forget this queue entry and keep any files on disk.");
    openClip->setIcon(workspaceIcon(QStyle::SP_DialogOpenButton, true));
    openClip->setProperty("primary", true);
    queueHeader->addWidget(filters);
    layout->addLayout(queueHeader);
    layout->addWidget(list, 1);
    layout->addWidget(message);
    layout->addWidget(buttons);

    QList<ClipQueue::Entry> entries;
    QString selectedPath;
    auto selectedEntries = [&] {
        QList<ClipQueue::Entry> selected;
        for (auto *item : list->selectedItems()) selected.append(entries.at(list->indexOfTopLevelItem(item)));
        return selected;
    };
    auto updateButtons = [&] {
        const auto selected = selectedEntries();
        const auto available = std::count_if(selected.begin(), selected.end(),
            [](const auto &entry) { return QFileInfo(entry.path).isFile(); });
        openClip->setEnabled(selected.size() == 1 && available == 1);
        trash->setEnabled(!selected.isEmpty() && available == selected.size());
        trash->setText(selected.size() > 1 ? tr("Trash %1 originals…").arg(selected.size()) : tr("Trash original…"));
        remove->setEnabled(!selected.isEmpty() && ((filters->currentIndex() == 1) || available == 0));
        changeState->setEnabled(selected.size() == 1);
    };
    bool selectFirst = true;
    auto refreshQueue = [&] {
        QSet<QString> selectedIds;
        for (const auto &entry : selectedEntries()) selectedIds.insert(entry.id);
        const QSignalBlocker blocked(list);
        list->clear();
        bool readError = false;
        entries = queue.entries((filters->currentIndex() == 1), &readError);
        for (int i = 0; i < entries.size(); ++i) {
            const auto &entry = entries.at(i);
            QString label = QFileInfo(entry.path).fileName();
            if (!QFileInfo(entry.path).isFile()) label += "   ·   File missing";
            auto *item = new QTreeWidgetItem(list, {label, QFileInfo(entry.path).dir().dirName(),
                QLocale().toString(entry.savedAt.toLocalTime(), QLocale::ShortFormat)});
            item->setToolTip(0, entry.path);
            if (selectedIds.contains(entry.id)) item->setSelected(true);
        }
        queue.markSeen(entries);
        if (selectFirst && !entries.isEmpty()) list->setCurrentItem(list->topLevelItem(0));
        selectFirst = false;
        changeState->setText((filters->currentIndex() == 1) ? "Move Back to Queue" : "Mark Done");
        if (readError) message->setText("Some queue entries could not be read.");
        else if (entries.isEmpty())
            message->setText((filters->currentIndex() == 1) ? "No completed clips." : "No clips waiting to be trimmed.");
        else message->clear();
        updateButtons();
    };
    auto openSelected = [&] {
        const auto selected = selectedEntries();
        if (selected.size() != 1) return;
        const auto path = selected.first().path;
        if (!QFileInfo(path).isFile()) {
            refreshQueue();
            message->setText("This clip file is missing.");
            return;
        }
        selectedPath = path;
        dialog.accept();
    };

    connect(filters, &QTabBar::currentChanged, &dialog, [&] { selectFirst = true; refreshQueue(); });
    connect(list, &QTreeWidget::itemSelectionChanged, &dialog, updateButtons);
    connect(list, &QTreeWidget::itemDoubleClicked, &dialog, openSelected);
    connect(openClip, &QPushButton::clicked, &dialog, openSelected);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(changeState, &QPushButton::clicked, &dialog, [&] {
        const auto selected = selectedEntries();
        if (selected.size() != 1) return;
        const bool changed = queue.setCompleted(selected.first(), !(filters->currentIndex() == 1));
        refreshQueue();
        if (!changed) message->setText("Could not update this clip's queue status.");
    });
    connect(remove, &QPushButton::clicked, &dialog, [&] {
        const bool done = (filters->currentIndex() == 1);
        QStringList failed;
        for (const auto &entry : selectedEntries()) {
            if ((!done && QFileInfo(entry.path).isFile()) || !queue.removeEntry(entry, done))
                failed.append(entry.path);
        }
        refreshQueue();
        if (!failed.isEmpty())
            QMessageBox::warning(&dialog, "Queue entries kept", failed.join('\n'));
    });
    connect(trash, &QPushButton::clicked, &dialog, [&] {
        trashClips(selectedEntries(), (filters->currentIndex() == 1), &dialog);
        refreshQueue();
    });
    QFileSystemWatcher watcher;
    const bool watching = watcher.addPath(queue.directory());
    connect(&watcher, &QFileSystemWatcher::directoryChanged, &dialog, refreshQueue);
    refreshQueue();
    if (!watching) message->setText("Reopen Clips to Trim to see new saves.");
    if (dialog.exec() == QDialog::Accepted) openFile(selectedPath);
    else updateQueueActions();
    refreshHome();
}

void Editor::finishHold()
{
    reverseStepTimer.stop();
    reverseStepTime.invalidate();
    if (repeatingStep) {
        requestedFrame.reset();
        pendingStep = 0;
        if (status->text() == "Finding nearby frames…") status->clear();
    }
    if (forwardPlaying) {
        player.pause();
        const auto frame = player.videoSink()->videoFrame();
        if (frame.startTime() >= 0) steppedFrameUs = frame.startTime();
        refresh();
    }
    heldDirection = 0;
    repeatingStep = forwardPlaying = false;
}

bool Editor::event(QEvent *event)
{
    if (event->type() == QEvent::WindowDeactivate && heldDirection) finishHold();
    if (event->type() == QEvent::WindowStateChange &&
        static_cast<QWindowStateChangeEvent *>(event)->oldState().testFlag(Qt::WindowMinimized) &&
        !isMinimized())
        refreshHome();
    return QWidget::event(event);
}

int Editor::stepDirection(const QKeyEvent *event) const
{
    const QKeySequence key(event->keyCombination());
    if (key == shortcuts[StepBack]) return -1;
    if (key == shortcuts[StepForward]) return 1;
    return 0;
}

void Editor::handleStepPress(QKeyEvent *event)
{
    const int direction = stepDirection(event);
    if (!event->isAutoRepeat()) {
        if (heldDirection) finishHold();
        heldDirection = direction;
        stepFrame(direction);
    } else if (heldDirection == direction) {
        const bool firstRepeat = !repeatingStep;
        repeatingStep = true;
        if (direction > 0 && !forwardPlaying) {
            pendingStep = 0;
            if (status->text() == "Finding nearby frames…") status->clear();
            leaveCachedPreview();
            steppedFrameUs.reset();
            forwardPlaying = true;
            player.play();
        } else if (direction < 0 && firstRepeat) {
            advanceReverseHold();
        }
    }
    event->accept();
}

void Editor::advanceReverseHold()
{
    if (pendingStep || !repeatingStep || heldDirection != -1) return;
    if (requestedFrame) return;
    if (!frameTimesUs.empty() && playheadUs() <= frameTimesUs.front() &&
        !videoPacketTimesUs.empty() && frameTimesUs.front() == videoPacketTimesUs.front())
        return;
    reverseStepTime.start();
    stepFrame(-1);
}

void Editor::stepFrame(int direction)
{
    if (source.isEmpty() || !player.isSeekable()) return;
    previewing = false;
    player.pause();
    const auto visible = player.videoSink()->videoFrame();
    const qint64 presentedUs = steppedFrameUs.value_or(visible.startTime() >= 0
        ? visible.startTime() : player.position() * 1000);
    const qint64 positionUs = requestedFrame.value_or(presentedUs);
    // Packet PTS supply a fast hint after a jump. Only a decoded image with
    // the requested timestamp can be shown.
    if (seekAdjacentFrame(positionUs, direction)) return;
    if (frameWindowCenterUs == positionUs) return;
    pendingStep = direction;
    status->setText("Finding nearby frames…");
    if (probe.state() != QProcess::NotRunning || frameProbe.state() != QProcess::NotRunning) return;

    probeFrames(positionUs);
}

void Editor::probeFrames(qint64 positionUs)
{
    if (frameProbe.state() != QProcess::NotRunning || probe.state() != QProcess::NotRunning) return;
    frameProbeCenterUs = positionUs;
    auto fromUs = positionUs - 1000000;
    auto untilUs = positionUs + 1000000;
    // Packet timestamps extend the window across sparse or uneven video.
    // The actual step still uses timestamps from decoded frames.
    const auto packet = std::upper_bound(videoPacketTimesUs.begin(), videoPacketTimesUs.end(), positionUs);
    if (packet - videoPacketTimesUs.begin() >= 2)
        fromUs = std::min(fromUs, *std::prev(packet, 2) - 20000);
    if (packet != videoPacketTimesUs.end())
        untilUs = std::max(untilUs, *packet + 150000);
    const auto seconds = [this](qint64 relativeUs) {
        return QString::number((relativeUs + mediaOriginUs) / 1000000.0, 'f', 6);
    };
    // Omit the start seek at the beginning so ffprobe reads from the first packet.
    const auto interval = (fromUs > 0 ? seconds(fromUs) : QString()) + '%' + seconds(untilUs);
    frameProbe.start("ffprobe", {"-v", "error", "-select_streams", "v:0", "-read_intervals", interval,
        "-show_frames", "-show_entries", "frame=best_effort_timestamp_time:format=start_time",
        "-of", "compact=p=0:nk=0", source});
}

QSize Editor::stepPreviewSize() const
{
    const auto pixels = previewStack->size() * previewStack->devicePixelRatioF();
    const QSize limit = pixels.width() >= pixels.height() ? QSize(3840, 2160) : QSize(2160, 3840);
    return pixels.width() > limit.width() || pixels.height() > limit.height()
        ? pixels.scaled(limit, Qt::KeepAspectRatio) : pixels;
}

bool Editor::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == homePage && event->type() == QEvent::Show)
        refreshHome();
    if (watched == previewStack && (event->type() == QEvent::Resize ||
        event->type() == QEvent::ScreenChangeInternal))
        previewResizeTimer.start();
    const auto type = event->type();
    if ((type == QEvent::ShortcutOverride || type == QEvent::KeyPress || type == QEvent::KeyRelease) &&
        pages->currentWidget() == editPage && !source.isEmpty() && player.isSeekable() &&
        !QApplication::activePopupWidget() && !QApplication::activeModalWidget()) {
        const auto *widget = qobject_cast<QWidget *>(watched);
        auto *key = static_cast<QKeyEvent *>(event);
        if (widget && widget->window() == this) {
            if (type == QEvent::KeyRelease) {
                if (heldDirection && key->key() == shortcuts[heldDirection < 0 ? StepBack : StepForward][0].key()) {
                    if (!key->isAutoRepeat()) finishHold();
                    return true;
                }
            } else if (stepDirection(key)) {
                if (type == QEvent::KeyPress) handleStepPress(key);
                else key->accept();
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

bool Editor::seekAdjacentFrame(qint64 positionUs, int direction)
{
    const auto &nearby = stepIndex(positionUs);
    const bool atEdge = !nearby.empty() && (direction < 0 ? positionUs <= nearby.front()
                                                         : positionUs >= nearby.back());
    const auto &index = atEdge && !videoPacketTimesUs.empty() ? videoPacketTimesUs : nearby;
    const auto after = std::upper_bound(index.begin(), index.end(), positionUs);
    if (direction < 0 && after - index.begin() < 2) return false;
    if (direction > 0 && after == index.end()) return false;
    const auto frame = direction > 0 ? after : std::prev(after, 2);
    requestedDirection = direction;
    stepFrames.setPreviewSize(stepPreviewSize());
    auto image = stepFrames.image(*frame);
    if (image.isNull()) {
        requestedFrame = *frame;
        if (!stepFrames.busy()) loadFrameBatch(*frame, direction);
    } else {
        requestedFrame.reset();
        displayStep(*frame, image);
    }
    return true;
}

const std::vector<qint64> &Editor::stepIndex(qint64 position) const
{
    if (!frameTimesUs.empty() && frameTimesUs.front() <= position && position <= frameTimesUs.back())
        return frameTimesUs;
    return videoPacketTimesUs;
}

void Editor::loadFrameBatch(qint64 target, int direction)
{
    const auto &index = stepIndex(target);
    auto it = std::lower_bound(index.begin(), index.end(), target);
    if (it == index.end() || *it != target) {
        batchTargetUs = target;
        stepFrames.load(source, target, target);
        return;
    }
    const auto behind = direction < 0 ? StepFrames::batchSize - 2 : 2;
    const auto start = it - std::min<std::ptrdiff_t>(it - index.begin(), behind);
    batchTargetUs = target;
    stepFrames.load(source, *start, target);
}

void Editor::displayStep(qint64 target, const QImage &image)
{
    steppedFrameUs = target;
    frameCanvas->image = image;
    previewStack->setCurrentWidget(frameCanvas);
    frameCanvas->update();
    const QSignalBlocker block(timeline);
    timeline->setValue(int(target / 1000));
    refresh();
    if (heldDirection == -1 && repeatingStep) {
        // JPEG decoding is part of the frame interval.
        const auto elapsed = reverseStepTime.isValid() ? reverseStepTime.elapsed() : 0;
        reverseStepTimer.start(int(std::max<qint64>(1, 16 - elapsed)));
    }

    const int direction = requestedDirection;
    const auto &index = stepIndex(target);
    const auto it = std::lower_bound(index.begin(), index.end(), target);
    if (!stepFrames.busy()) {
        for (int distance = 1; distance <= StepFrames::batchSize / 2; ++distance) {
            const auto ahead = it - index.begin() + direction * distance;
            if (ahead < 0 || ahead >= std::ssize(index)) break;
            if (stepFrames.contains(index[ahead])) continue;
            loadFrameBatch(index[ahead], direction);
            break;
        }
    }
}

void Editor::mark(bool first)
{
    if (player.duration() <= 0) return;
    auto position = playheadUs();
    if (forwardPlaying) {
        const auto frame = player.videoSink()->videoFrame();
        if (frame.startTime() >= 0) position = frame.startTime();
    }
    if ((first && position >= endUs) || (!first && position <= startUs)) {
        status->setText("The out point must follow the in point.");
        return;
    }
    if (first) startUs = position;
    else endUs = position;
    edited = true;
    previewing = false;
    status->clear();
    refresh();
}

void Editor::preview()
{
    auto cut = losslessRange(keysUs, startUs, endUs);
    if (!cut || endUs <= startUs) return;
    if (player.playbackState() == QMediaPlayer::PlayingState) {
        player.pause();
        previewing = false;
        return;
    }
    clearFrameStep();
    player.setPosition(qRound64(cut->startUs / 1000.0));
    previewing = true;
    player.play();
}

void Editor::exportClip()
{
    auto cut = losslessRange(keysUs, startUs, endUs);
    if (exporter.isBusy() || endUs <= startUs) return;
    if (!cut) {
        status->setText("Export needs an indexed keyframe at or before the in point.");
        return;
    }
    exportStartUs = cut->startUs;
    exportDurationUs = cut->durationUs;
    QFileInfo input(source);
    const auto folder = saveFolders().trims;
    const bool usePreferredFolder = !folder.isEmpty() && QFileInfo(folder).isDir();
    if (!folder.isEmpty() && !usePreferredFolder)
        status->setText("The preferred trim folder is unavailable. Choose a destination for this export.");
    const QDir exportDir = usePreferredFolder ? QDir(folder) : input.dir();
    saveClip(exportDir.filePath(input.completeBaseName() + "-trim"), false);
}

void Editor::saveClip(const QString &suggestedName, bool mkvOnly)
{
    const QString mp4Filter = "MP4 (*.mp4)";
    const QString mkvFilter = "Matroska (*.mkv)";
    QString selected = mkvOnly ? mkvFilter : mp4Filter;
    const QString filters = mkvOnly ? mkvFilter : mp4Filter + ";;" + mkvFilter;
    const auto available = ClipExporter::availableStem(suggestedName, mkvOnly);
    destination = QFileDialog::getSaveFileName(this, "Export clip", available, filters, &selected);
    if (destination.isEmpty()) return;
    const bool mp4 = selected == mp4Filter;
    const QString suffix = mp4 ? ".mp4" : ".mkv";
    // The format dropdown owns the extension, including when the user switches formats.
    if (destination.endsWith(".mp4", Qt::CaseInsensitive) ||
        destination.endsWith(".mkv", Qt::CaseInsensitive))
        destination.chop(4);
    destination += suffix;
    exporter.start(source, destination, mp4 ? ClipExporter::Format::Mp4 : ClipExporter::Format::Mkv,
        exportStartUs, exportDurationUs);
}

void Editor::closeEvent(QCloseEvent *event)
{
    if (exporter.isBusy()) {
        status->setText("Export in progress. Close the window after it finishes.");
        event->ignore();
    } else {
        previewing = false;
        player.pause();
        clearFrameStep();
        QWidget::closeEvent(event);
    }
}

void Editor::openExternalFile(const QString &file)
{
    showAndActivate();
    if (QApplication::activeModalWidget()) return;
    if (exporter.isBusy()) {
        QMessageBox::information(this, "Open video", "Wait for the current export to finish, then open the video again.");
        return;
    }
    if (QFileInfo(file).isFile()) openFile(file);
}

void Editor::showAndActivate()
{
    if (isMinimized()) showNormal();
    else show();
    auto *window = QApplication::activeModalWidget();
    if (!window) window = this;
    window->raise();
    window->activateWindow();
}

void Editor::setReplayHotkeyHandler(std::function<void(const QString &)> handler)
{
    replayHotkeyChanged = std::move(handler);
}

void Editor::setSettingsEnabled(bool enabled)
{
    settingsButton->setEnabled(enabled);
}

void Editor::setReplayActions(QAction *state, QAction *start, QAction *stop)
{
    auto bind = [this](QPushButton *button, QAction *action, QStyle::StandardPixmap symbol) {
        button->setIcon(workspaceIcon(symbol, button == stopReplay));
        button->setEnabled(action->isEnabled());
        connect(action, &QAction::changed, button, [button, action] { button->setEnabled(action->isEnabled()); });
        connect(button, &QPushButton::clicked, action, &QAction::trigger);
        button->show();
    };
    bind(startReplay, start, QStyle::SP_MediaPlay);
    bind(stopReplay, stop, QStyle::SP_MediaStop);
    const auto updateStatus = [this, state] {
        QString text = state->text();
        text.replace("Replay is buffering · Save with ", "Buffering · ");
        replayStatus->setText(text.startsWith("Buffering") ? QStringLiteral("●  ") + text : text);
    };
    connect(state, &QAction::changed, this, updateStatus);
    updateStatus();
}

void Editor::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    const double ratio = std::min(width()/690.0, height()/400.0);
    const int step = std::clamp(int(ratio * 8), 8, 20);
    styleWorkspace(editPage, width());
    if (step == layoutScale) return;
    layoutScale = step;
    const double scale = step / 8.0;
    auto bodyFont = QApplication::font();
    bodyFont.setPointSizeF(bodyFont.pointSizeF() * scale);
    homePage->setFont(bodyFont);
    homePage->setStyleSheet(QStringLiteral(
        "QLabel, QPushButton, QToolButton, QListWidget { font-size: %1pt; }"
        "QPushButton, QToolButton { padding: %2px %3px; }")
        .arg(bodyFont.pointSizeF()).arg(qRound(8 * scale)).arg(qRound(9 * scale)));
    homePage->layout()->setContentsMargins(qRound(28*scale), qRound(10*scale),
                                           qRound(28*scale), qRound(16*scale));
    homePage->layout()->setSpacing(qRound(12*scale));
    for (auto *panel : homePage->findChildren<QFrame *>()) {
        if (!panel->property("panel").toBool()) continue;
        const int inset = qRound(16*scale);
        panel->layout()->setContentsMargins(inset,inset,inset,inset);
        panel->layout()->setSpacing(qRound(12*scale));
    }
    for (auto *heading : homePage->findChildren<QLabel *>()) {
        if (heading->property("heading") == "section")
            heading->setStyleSheet(QStringLiteral("font-size: %1pt").arg(qRound(16 * scale)));
    }
    findChild<QLabel *>("homeBrand")->setStyleSheet(QStringLiteral("font-size: %1pt").arg(qRound(16 * scale)));
    const int iconSize = qRound(16 * scale);
    for (auto *button : homePage->findChildren<QAbstractButton *>())
        button->setIconSize(QSize(iconSize, iconSize));
    auto scaleIcon = [&](const char *name, const QIcon &icon, int logicalSize) {
        if (auto *label = findChild<QLabel *>(name)) {
            const int size = qRound(logicalSize * scale);
            label->setPixmap(icon.pixmap(QSize(size,size), devicePixelRatioF()));
        }
    };
    scaleIcon("brandIcon", QIcon(":/appearance/frog.png"), 38);
    scaleIcon("libraryIcon", workspaceIcon(QStyle::SP_DirIcon), 26);
    scaleIcon("replayIcon", workspaceIcon(QStyle::SP_BrowserReload), 26);
    sizeRecentRows();
}

void Editor::setupHome()
{
    auto *layout = new QVBoxLayout(homePage);
    layout->setContentsMargins(28, 12, 28, 22);
    layout->setSpacing(12);

    auto *panels = new QHBoxLayout;
    panels->setSpacing(16);
    layout->addLayout(panels);

    auto *clipsPanel = new QFrame;
    clipsPanel->setProperty("panel", true);
    auto *clipControls = new QVBoxLayout(clipsPanel);
    clipControls->setContentsMargins(22, 20, 22, 22);
    clipControls->setSpacing(10);
    auto *clipsHeading = new QLabel(tr("Clip library"));
    clipsHeading->setProperty("heading", "section");
    auto *libraryHeader = new QHBoxLayout;
    auto *libraryIcon = new QLabel;
    libraryIcon->setObjectName("libraryIcon");
    libraryHeader->addWidget(libraryIcon);
    libraryHeader->addWidget(clipsHeading, 1);
    clipControls->addLayout(libraryHeader);
    homeQueue = new QPushButton;
    homeQueue->setObjectName("homeQueue");
    connect(homeQueue, &QPushButton::clicked, this, &Editor::showClipQueue);
    libraryHeader->addWidget(homeQueue);
    clipControls->addWidget(new QLabel(tr("Trim queued clips or open a file")));

    auto *clipActions = new QHBoxLayout;
    auto *openFileButton = new QPushButton(tr("Open"));
    openFileButton->setIcon(workspaceIcon(QStyle::SP_DialogOpenButton));
    connect(openFileButton, &QPushButton::clicked, this, &Editor::open);
    resumeEditing = new QPushButton(tr("Resume"));
    resumeEditing->setIcon(workspaceIcon(QStyle::SP_MediaPlay));
    connect(resumeEditing, &QPushButton::clicked, this, [this] { pages->setCurrentWidget(editPage); });
    clipActions->addWidget(openFileButton);
    clipActions->addWidget(resumeEditing);

    clipControls->addLayout(clipActions);
    panels->addWidget(clipsPanel, 1);

    auto *replayPanel = new QFrame;
    replayPanel->setProperty("panel", true);
    auto *replayLayout = new QVBoxLayout(replayPanel);
    replayLayout->setContentsMargins(22, 20, 22, 22);
    replayLayout->setSpacing(10);
    auto *replayHeading = new QLabel(tr("Instant replay"));
    replayHeading->setProperty("heading", "section");
    auto *replayHeader = new QHBoxLayout;
    auto *replayIcon = new QLabel;
    replayIcon->setObjectName("replayIcon");
    replayHeader->addWidget(replayIcon);
    replayHeader->addWidget(replayHeading, 1);
    replayLayout->addLayout(replayHeader);
    replayStatus = new QLabel(tr("Replay capture is unavailable on this device."));
    replayStatus->setObjectName("replayStatus");
    replayStatus->setWordWrap(true);
    replayLayout->addWidget(replayStatus);
    auto *replayControls = new QHBoxLayout;
    startReplay = new QPushButton(tr("Start"));

    stopReplay = new QPushButton(tr("Stop"));
    stopReplay->setProperty("primary", true);
    for (auto *button : {startReplay, stopReplay}) {

        button->hide();
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        replayControls->addWidget(button);
    }

    replayLayout->addLayout(replayControls);
    panels->addWidget(replayPanel, 1);
    recent = new QListWidget;
    recent->setObjectName("recentClips");
    recent->setAccessibleName(tr("Recent queued clips"));
    recent->hide();
    layout->addWidget(recent);
    layout->addStretch();
    connect(recent, &QListWidget::itemActivated, this, [this](QListWidgetItem *item) {
        const auto path = item->data(Qt::UserRole).toString();
        if (QFileInfo::exists(path)) openFile(path);
        else showClipQueue();
    });


    auto *watcher = new QFileSystemWatcher(this);
    const ClipQueue queue;
    if (queue.ensureDirectory()) watcher->addPath(queue.directory());
    connect(watcher, &QFileSystemWatcher::directoryChanged, this, &Editor::refreshHome);
    homePage->installEventFilter(this);
}

void Editor::sizeRecentRows()
{
    if (!recent || !recent->count()) return;
    const int rowHeight = std::max(recent->fontMetrics().height() + 12, qRound(39 * layoutScale / 8.0));
    for (int i = 0; i < recent->count(); ++i)
        recent->item(i)->setSizeHint(QSize(1, rowHeight));
    recent->setFixedHeight(recent->count() * rowHeight + 2 * recent->frameWidth());
}

void Editor::refreshHome()
{
    if (!homeQueue || !homePage->isVisible() || isMinimized()) return;
    const auto pending = ClipQueue().entries(false);
    const bool hasNewClips = std::any_of(pending.begin(), pending.end(),
                                         [](const ClipQueue::Entry &entry) { return entry.unseen; });
    homeQueue->setText(QString::number(pending.size()));
    homeQueue->setAccessibleName(tr("%1 clips to trim").arg(pending.size()));
    recent->clear();
    for (const auto &entry : pending.mid(0, 3)) {
        auto *item = new QListWidgetItem(recent);
        const auto filename = QFileInfo(entry.path).fileName();
        item->setData(Qt::AccessibleTextRole, filename);
        auto *row = new QWidget;
        row->setAttribute(Qt::WA_TransparentForMouseEvents);
        auto *fields = new QHBoxLayout(row);
        fields->setContentsMargins(12, 4, 12, 4);
        auto *name = new QLabel(filename);
        name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        fields->addWidget(name, 1);
        auto *play = new QLabel(QStringLiteral("▶"));
        play->setForegroundRole(QPalette::Link);
        fields->addWidget(play);
        fields->addWidget(new QLabel(entry.savedAt.toLocalTime().toString("HH:mm:ss")));
        item->setSizeHint(row->sizeHint());
        recent->setItemWidget(item, row);
        item->setData(Qt::UserRole, entry.path);
        item->setToolTip(entry.path);
    }
    sizeRecentRows();
    recent->setVisible(!pending.isEmpty());
    const auto description = hasNewClips ? tr("New clips are ready to trim.") : QString();
    homeQueue->setToolTip(tr("Open clips to trim"));
    homeQueue->setAccessibleDescription(description);
    if (homeQueue->property("newClips").toBool() != hasNewClips) {
        homeQueue->setProperty("newClips", hasNewClips);
        homeQueue->style()->unpolish(homeQueue);
        homeQueue->style()->polish(homeQueue);
        homeQueue->update();
    }
    resumeEditing->setEnabled(!source.isEmpty());
}

Editor::Shortcuts Editor::defaultShortcuts()
{
    return {Qt::Key_K, Qt::Key_Comma, Qt::Key_Period, Qt::Key_I, Qt::Key_O,
            Qt::Key_Space, Qt::Key_Return, QKeySequence(QKeySequence::Open)};
}

QString Editor::shortcutError(const Shortcuts &keys)
{
    const QList<QKeySequence> reserved{Qt::Key_Escape, Qt::Key_Tab,
                                       Qt::SHIFT | Qt::Key_Tab, Qt::Key_Backtab};
    for (auto it = keys.begin(); it != keys.end(); ++it) {
        if (it->count() != 1 || (*it)[0].key() == Qt::Key_unknown)
            return tr("Choose one key or key combination for each action.");
        if (reserved.contains(*it))
            return tr("%1 is reserved by another control.").arg(it->toString(QKeySequence::NativeText));
        if (std::find(keys.begin(), it, *it) != it)
            return tr("%1 is assigned to more than one action.").arg(it->toString(QKeySequence::NativeText));
    }
    return {};
}

void Editor::applyShortcuts()
{
    const auto label = [this](Shortcut action) { return shortcuts[action].toString(QKeySequence::NativeText); };
    for (auto action : {PlayPause, MarkIn, MarkOut, Preview, Export, Open}) {
        auto *button = shortcutButtons[action];
        button->setText(button->property("actionLabel").toString() + "   " + label(action));
        shortcutActions[action]->setKey(shortcuts[action]);
    }
    timeline->setToolTip(tr("Tap %1 to step backward or %2 to step forward. Hold %1 to keep stepping backward or %2 to play until release.")
                         .arg(label(StepBack), label(StepForward)));
}

void Editor::showSettings()
{
    if (!settingsButton->isEnabled() || QApplication::activeModalWidget()) return;
    finishHold();
    WorkspaceDialog dialog(this);
    dialog.setWindowTitle(tr("Settings"));
    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(20, 18, 20, 18);
    layout->setSpacing(12);
    auto *heading = new QLabel(tr("Settings"));
    heading->setProperty("heading", "section");
    layout->addWidget(heading);
    auto *body = new QHBoxLayout;
    layout->addLayout(body, 1);
    auto *sidebar = new QListWidget;
    sidebar->setObjectName("settingsSections");
    sidebar->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    body->addWidget(sidebar);
    auto *tabs = new QStackedWidget;
    body->addWidget(tabs, 1);
    connect(sidebar, &QListWidget::currentRowChanged, tabs, &QStackedWidget::setCurrentIndex);
    connect(tabs, &QStackedWidget::currentChanged, sidebar, qOverload<int>(&QListWidget::setCurrentRow));
    auto addPage = [&](QWidget *page, const QString &name, QStyle::StandardPixmap symbol) {
        new QListWidgetItem(workspaceIcon(symbol), name, sidebar);
        tabs->addWidget(page);
    };
#ifdef Q_OS_WIN
    SaveReplaySettings saveReplay;
    QWidget *replayPage = nullptr;
    if (replayHotkeyChanged) {
        replayPage = new QWidget;
        addPage(replayPage, tr("Replay"), QStyle::SP_BrowserReload);
        saveReplay = createReplaySettingsPage(*replayPage);
    }
#endif
    auto *folders = new QWidget;
    addPage(folders, tr("Save folders"), QStyle::SP_DirIcon);
    const auto saveFoldersPage = createSaveFoldersPage(*folders);

    auto *shortcutPage = new QWidget;
    addPage(shortcutPage, tr("Editor shortcuts"), QStyle::SP_FileDialogDetailedView);
    auto *form = new QFormLayout(shortcutPage);
    form->setContentsMargins(18, 16, 18, 16);
    form->setVerticalSpacing(8);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    const std::array labels{tr("Play / pause"), tr("Step backward"), tr("Step forward"),
                            tr("Set in"), tr("Set out"), tr("Preview"), tr("Export"), tr("Open file")};
    std::array<QKeySequenceEdit *, ShortcutCount> fields;
    for (int i = 0; i < ShortcutCount; ++i) {
        fields[i] = new QKeySequenceEdit(shortcuts[i], &dialog);
        fields[i]->setMaximumSequenceLength(1);
        form->addRow(labels[i], fields[i]);
    }
    auto *message = new QLabel;
    message->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    message->setWordWrap(true);
    layout->addWidget(message);
    auto *restoreDefaults = new QPushButton(tr("Restore shortcut defaults"));
    form->addRow(QString(), restoreDefaults);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Save)->setProperty("primary", true);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(restoreDefaults, &QPushButton::clicked, &dialog, [&] {
        const auto defaults = defaultShortcuts();
        for (int i = 0; i < ShortcutCount; ++i) fields[i]->setKeySequence(defaults[i]);
        message->clear();
    });
    auto *themePage = new QWidget;
    auto *themeForm = new QFormLayout(themePage);
    auto *theme = new QComboBox;
    theme->addItems({"Lily Pond", "Nord", "Tokyo Night", "Catppuccin Mocha"});
    theme->setCurrentText(QSettings("Klippit","Klippit").value("appearance/theme","Lily Pond").toString());
    themeForm->addRow(tr("Color theme"), theme);
    addPage(themePage, tr("Themes"), QStyle::SP_DesktopIcon);
    QString newHotkey;
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        Shortcuts chosen;
        QStringList stored;
        for (int i = 0; i < ShortcutCount; ++i) {
            chosen[i] = fields[i]->keySequence();
            stored.append(chosen[i].toString(QKeySequence::PortableText));
        }
        const auto error = shortcutError(chosen);
        if (!error.isEmpty()) {
            tabs->setCurrentWidget(shortcutPage);
            message->setText(error);
            return;
        }
        QSettings settings("Klippit", "Klippit");
#ifdef Q_OS_WIN
        if (saveReplay) {
            const QList<QKeySequence> editorKeys(chosen.begin(), chosen.end());
            const auto replayError = saveReplay(settings, editorKeys, newHotkey);
            if (!replayError.isEmpty()) {
                tabs->setCurrentWidget(replayPage);
                message->setText(replayError);
                return;
            }
        }
#endif
        saveFoldersPage(settings);
        settings.setValue("editor/shortcuts", stored);
        settings.setValue("appearance/theme", theme->currentText());
        settings.sync();
        if (settings.status() != QSettings::NoError) {
            message->setText(tr("Could not save settings."));
            return;
        }
        applyAppStyle(*qApp);
        shortcuts = chosen;
        applyShortcuts();
        dialog.accept();
    });
    dialog.resize(680, dialog.sizeHint().height());
    if (dialog.exec() == QDialog::Accepted && !newHotkey.isEmpty() && replayHotkeyChanged)
        replayHotkeyChanged(newHotkey);
}

Editor::Editor()
    : timeline(new TimelineSlider),
      markers(new ClipMarkers(timeline)),
      title(new FilenameLabel("Open a replay")),
      times(new QLabel),
      status(new QLabel),
      markDoneButton(new QPushButton("Mark done")),
      trashButton(new QPushButton("Trash original…")),
      closeClipButton(new QPushButton(tr("Close clip"))),
      settingsButton(new QPushButton(tr("Settings…"))),
      pages(new QStackedWidget(this)),
      homePage(new QWidget),
      editPage(new QWidget)
{
    setWindowTitle("Klippit");
    resize(860, 490);
    auto *windowLayout = new QVBoxLayout(this);
    windowLayout->setContentsMargins(0, 0, 0, 0);
    windowLayout->setSpacing(0);
    auto *navigation = new QHBoxLayout;
    navigation->setContentsMargins(28, 16, 28, 0);
    auto *homeButton = new QPushButton("Back to Home");
    homeButton->setIcon(workspaceIcon(QStyle::SP_ArrowBack));
    auto *frog = new QLabel;
    frog->setObjectName("brandIcon");
    frog->setPixmap(QPixmap(":/appearance/frog.png").scaled(38,38,Qt::KeepAspectRatio,Qt::SmoothTransformation));
    navigation->addWidget(frog);
    auto *brand = new QLabel(tr("Klippit"));
    brand->setObjectName("homeBrand");
    brand->setProperty("heading", "section");
    navigation->addWidget(brand);
    navigation->addWidget(homeButton);
    closeClipButton->hide();
    closeClipButton->setToolTip(tr("Release the video file and clear its trim marks"));
    navigation->addWidget(closeClipButton);
    connect(closeClipButton, &QPushButton::clicked, this, [this] {
        if (exporter.isBusy() || source.isEmpty()) return;
        openFile({});
        pages->setCurrentWidget(homePage);
    });
    navigation->addStretch();
    settingsButton->setText(QStringLiteral("⚙"));
    settingsButton->setAccessibleName(tr("Settings"));
    settingsButton->setToolTip(tr("Settings"));
    navigation->addWidget(settingsButton);
    connect(settingsButton, &QPushButton::clicked, this, &Editor::showSettings);
    windowLayout->addLayout(navigation);
    windowLayout->addWidget(pages, 1);
    setupHome();
    pages->addWidget(homePage);
    pages->addWidget(editPage);
    homeButton->hide();
    connect(pages, &QStackedWidget::currentChanged, this, [this, homeButton, brand, frog] {
        frog->setVisible(pages->currentWidget() == homePage);
        brand->setVisible(pages->currentWidget() == homePage);
        homeButton->setVisible(pages->currentWidget() == editPage);
    });
    connect(homeButton, &QPushButton::clicked, this, [this] {
        if (exporter.isBusy()) {
            status->setText("Export in progress. Return to Home after it finishes.");
            return;
        }
        previewing = false;
        player.pause();
        clearFrameStep();
        pages->setCurrentWidget(homePage);
    });

    auto *layout = new QVBoxLayout(editPage);
    layout->setContentsMargins(28, 16, 28, 22);
    layout->setSpacing(12);
    title->setProperty("heading", "section");
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    times->setProperty("muted", true);
    status->setProperty("muted", true);
    auto *video = new QVideoWidget;
    auto videoPalette = video->palette();
    videoPalette.setColor(QPalette::Window, QColor("#101419"));
    video->setPalette(videoPalette);
    video->setAutoFillBackground(true);
    auto *heading = new QHBoxLayout;
    heading->addWidget(title, 1);
    markDoneButton->setIcon(workspaceIcon(QStyle::SP_DialogApplyButton));
    heading->addWidget(markDoneButton);
    trashButton->setIcon(workspaceIcon(QStyle::SP_TrashIcon));
    heading->addWidget(trashButton);
    layout->addLayout(heading);
    updateQueueActions();
    connect(markDoneButton, &QPushButton::clicked, this, &Editor::markDone);
    connect(trashButton, &QPushButton::clicked, this, [this] {
        if (source.isEmpty()) return;
        if (queueEntry) {
            trashClips({*queueEntry}, clipCompleted, this);
        } else {
            // A video opened outside the queue has no queue record to remove.
            trashClips({ClipQueue::Entry{.path = source}}, false, this);
        }
    });
    previewStack = new QStackedWidget;
    frameCanvas = new FrameCanvas;
    previewStack->addWidget(video);
    previewStack->addWidget(frameCanvas);
    previewResizeTimer.setSingleShot(true);
    previewResizeTimer.setInterval(150);
    connect(&previewResizeTimer, &QTimer::timeout, this, [this] {
        const auto target = requestedFrame ? requestedFrame : steppedFrameUs;
        if (!target || (previewStack->currentWidget() != frameCanvas && !requestedFrame)) return;
        if (stepFrames.setPreviewSize(stepPreviewSize())) {
            requestedFrame = target;
            loadFrameBatch(*target, requestedDirection);
        }
    });
    auto *viewer = new QFrame;
    viewer->setProperty("panel", true);
    auto *viewerLayout = new QVBoxLayout(viewer);
    viewerLayout->setContentsMargins(2, 2, 2, 2);
    viewerLayout->addWidget(previewStack);
    layout->addWidget(viewer, 1);
    auto *track = new QVBoxLayout;
    track->setSpacing(0);
    track->addWidget(markers);
    track->addWidget(timeline);
    layout->addLayout(track);
    auto *detail = new QHBoxLayout;
    detail->addWidget(times, 1);
    detail->addWidget(new QLabel(tr("Zoom")));
    auto *zoom = new QSlider(Qt::Horizontal);
    zoom->setAccessibleName(tr("Timeline zoom"));
    zoom->setRange(1,32);
    zoom->setFixedWidth(92);
    detail->addWidget(zoom);
    connect(zoom, &QSlider::valueChanged, markers, &ClipMarkers::setZoom);
    connect(markers, &ClipMarkers::zoomChanged, zoom, [zoom](int factor) {
        QSignalBlocker block(zoom);
        zoom->setValue(factor);
    });
    connect(markers, &ClipMarkers::boundaryMoved, this, [this](bool first, int ms) {
        if (exporter.isBusy() || endUs <= 0) return;
        const qint64 us = qint64(ms)*1000;
        if (first) startUs = std::min(us,endUs-1);
        else endUs = std::max(us,startUs+1);
        edited = true;
        refresh();
    });
    layout->addLayout(detail);
    auto *buttons = new QHBoxLayout;
    auto *controls = new QFrame;
    controls->setProperty("panel", true);
    auto *controlsLayout = new QVBoxLayout(controls);
    controlsLayout->setContentsMargins(12, 10, 12, 10);
    controlsLayout->setSpacing(8);
    controlsLayout->addLayout(buttons);
    controlsLayout->addWidget(status);
    layout->addWidget(controls);
    status->setWordWrap(true);
    auto action = [this](QHBoxLayout *row, QString label, Shortcut binding, auto fn) {
        auto *button = new QPushButton(label);
        button->setFocusPolicy(Qt::NoFocus);
        const std::array<QStyle::StandardPixmap, ShortcutCount> icons{
            QStyle::SP_MediaPlay, QStyle::SP_MediaSeekBackward, QStyle::SP_MediaSeekForward,
            QStyle::SP_MediaSkipBackward, QStyle::SP_MediaSkipForward, QStyle::SP_MediaPlay,
            QStyle::SP_DialogSaveButton, QStyle::SP_DialogOpenButton};
        button->setIcon(workspaceIcon(icons[binding], binding == Export));
        row->addWidget(button);
        if (binding == Export) button->setProperty("primary", true);
        connect(button, &QPushButton::clicked, this, fn);
        auto *shortcut = new QShortcut(binding == Open ? this : editPage);
        connect(shortcut, &QShortcut::activated, this, fn);
        button->setProperty("actionLabel", label);
        shortcutButtons[binding] = button;
        shortcutActions[binding] = shortcut;
    };
    action(heading, tr("Open"), Open, &Editor::open);
    auto *queueButton = new QPushButton("Clips to Trim");
    queueButton->setIcon(workspaceIcon(QStyle::SP_FileDialogDetailedView));
    queueButton->setFocusPolicy(Qt::NoFocus);
    heading->addWidget(queueButton);
    connect(queueButton, &QPushButton::clicked, this, [this]{ showClipQueue(); });
    action(buttons, tr("Play / pause"), PlayPause, [this]{
        previewing = false;
        if (player.playbackState() == QMediaPlayer::PlayingState) player.pause();
        else { clearFrameStep(); player.play(); refresh(); }
    });
    action(buttons, tr("Set in"), MarkIn, [this]{ mark(true); });
    action(buttons, tr("Set out"), MarkOut, [this]{ mark(false); });
    action(buttons, tr("Preview"), Preview, [this]{ preview(); });
    buttons->addStretch();
    action(buttons, tr("Export"), Export, [this]{ exportClip(); });
    shortcuts = defaultShortcuts();
    const auto stored = QSettings("Klippit", "Klippit").value("editor/shortcuts").toStringList();
    if (stored.size() == ShortcutCount || stored.size() == Preview) {
        auto saved = shortcuts;
        for (int i = 0; i < stored.size(); ++i)
            saved[i] = QKeySequence::fromString(stored[i], QKeySequence::PortableText);
        if (shortcutError(saved).isEmpty()) shortcuts = saved;
    }
    applyShortcuts();
    qApp->installEventFilter(this);
    connect(&probe, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error){
        if (error == QProcess::FailedToStart) status->setText("Could not start ffprobe. Check PATH.");
    });
    connect(&probe, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit){
        const auto resumeStep = qScopeGuard([this] {
            if (pendingStep && frameProbe.state() == QProcess::NotRunning)
                stepFrame(std::exchange(pendingStep, 0));
        });
        auto doc = QJsonDocument::fromJson(probe.readAllStandardOutput()).object();
        if (code != 0 || exit != QProcess::NormalExit) {
            status->setText("Keyframe indexing failed. " + QString::fromUtf8(probe.readAllStandardError()).right(400));
            return;
        }
        auto origin = doc["format"].toObject()["start_time"].toString().toDouble();
        mediaOriginUs = qRound64(origin * 1000000);
        for (auto value : doc["packets"].toArray()) {
            auto packet = value.toObject();
            auto flags = packet["flags"].toString();
            if (flags.contains('D')) continue;
            bool ok = false;
            auto seconds = packet["pts_time"].toString().toDouble(&ok);
            if (!ok || seconds < origin) continue;
            const auto timeUs = qRound64(seconds * 1000000) - mediaOriginUs;
            videoPacketTimesUs.push_back(timeUs);
            if (flags.contains('K')) keysUs.push_back(timeUs);
        }
        std::sort(videoPacketTimesUs.begin(), videoPacketTimesUs.end());
        videoPacketTimesUs.erase(std::unique(videoPacketTimesUs.begin(), videoPacketTimesUs.end()),
                                 videoPacketTimesUs.end());
        std::sort(keysUs.begin(), keysUs.end());
        if (!keysUs.empty() && !edited) startUs = keysUs.front();
        if (frameProbe.state() == QProcess::NotRunning)
            status->setText(keysUs.empty() ? "No usable video keyframes found." : "Keyframes ready.");
        refresh();
        if (!pendingStep) probeFrames(playheadUs());
    });
    connect(&frameProbe, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        pendingStep = 0;
        status->setText("Could not start ffprobe to index video frames.");
    });
    connect(&frameProbe, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit) {
        const int direction = std::exchange(pendingStep, 0);
        if (code != 0 || exit != QProcess::NormalExit) {
            if (direction) status->setText("Could not index video frames.");
            return;
        }
        qint64 originUs = mediaOriginUs;
        std::vector<qint64> frames;
        while (frameProbe.canReadLine()) {
            const QByteArray line = frameProbe.readLine();
            const auto delimiter = line.indexOf('|');
            const auto field = QByteArrayView(line).first(delimiter < 0 ? line.size() : delimiter);
            const auto separator = field.indexOf('=');
            if (separator < 0) continue;
            const auto name = field.first(separator);
            bool ok = false;
            const double seconds = field.sliced(separator + 1).toDouble(&ok);
            if (!ok) continue;
            if (name == "start_time") originUs = qRound64(seconds * 1000000);
            else if (name == "best_effort_timestamp_time") frames.push_back(qRound64(seconds * 1000000));
        }
        for (auto &frame : frames) frame -= originUs;
        const auto extent = std::minmax_element(frames.begin(), frames.end());
        if (frames.empty() || frameTimesUs.empty() || *extent.first > frameTimesUs.back() ||
            *extent.second < frameTimesUs.front()) frameTimesUs.clear();
        frameTimesUs.insert(frameTimesUs.end(), frames.begin(), frames.end());
        std::sort(frameTimesUs.begin(), frameTimesUs.end());
        frameTimesUs.erase(frameTimesUs.begin(), std::lower_bound(frameTimesUs.begin(), frameTimesUs.end(), 0));
        frameTimesUs.erase(std::unique(frameTimesUs.begin(), frameTimesUs.end()), frameTimesUs.end());
        // Bound retained history when stepping through a long recording.
        frameTimesUs.erase(frameTimesUs.begin(), std::lower_bound(frameTimesUs.begin(),
            frameTimesUs.end(), std::min(frameProbeCenterUs, playheadUs()) - 5000000));
        frameTimesUs.erase(std::upper_bound(frameTimesUs.begin(), frameTimesUs.end(),
            std::max(frameProbeCenterUs, playheadUs()) + 5000000), frameTimesUs.end());
        if (frameTimesUs.empty()) frameWindowCenterUs.reset();
        else frameWindowCenterUs = frameProbeCenterUs;
        if (!direction) return;
        status->clear();
        if (qAbs(playheadUs() - frameProbeCenterUs) > 1000000 &&
            (frameTimesUs.empty() || playheadUs() < frameTimesUs.front() || playheadUs() > frameTimesUs.back()))
            stepFrame(direction);
        else if (frameTimesUs.empty()) status->setText("No video frames found near the playhead.");
        else seekAdjacentFrame(playheadUs(), direction);
    });
    reverseStepTimer.setTimerType(Qt::PreciseTimer);
    reverseStepTimer.setSingleShot(true);
    connect(&reverseStepTimer, &QTimer::timeout, this, &Editor::advanceReverseHold);
    player.setVideoOutput(video);
    connect(&stepFrames, &StepFrames::loaded, this, [this] {
        if (!requestedFrame) return;
        const auto target = *requestedFrame;
        const auto image = stepFrames.image(target);
        if (!image.isNull()) {
            requestedFrame.reset();
            displayStep(target, image);
        } else if (batchTargetUs != target) {
            loadFrameBatch(target, requestedDirection);
        } else {
            requestedFrame.reset();
            const auto position = playheadUs();
            if (frameProbeCenterUs != position || frameWindowCenterUs != position) {
                pendingStep = requestedDirection;
                probeFrames(position);
            } else {
                status->setText("Could not decode the selected preview frame.");
            }
        }
    });
    player.setAudioOutput(&audio);
    connect(&player, &QMediaPlayer::durationChanged, this, [this](qint64 d){
        timeline->setRange(0, int(d));
        if (!edited) endUs = d * 1000;
        refresh();
    });
    connect(&player, &QMediaPlayer::positionChanged, this, [this](qint64 p){
        if (!timeline->isSliderDown()) {
            QSignalBlocker block(timeline);
            timeline->setValue(int(steppedFrameUs ? *steppedFrameUs / 1000 : p));
        }
        if (previewing && p * 1000 >= endUs) {
            previewing = false;
            player.pause();
            player.setPosition((endUs + 999) / 1000);
        }
        refresh();
    });
    connect(timeline, &QSlider::sliderReleased, this, [this] { probeFrames(playheadUs()); });
    connect(timeline, &QSlider::valueChanged, this, [this](int p){
        clearFrameStep();
        previewing = false;
        player.setPosition(p);
    });
    connect(&player, &QMediaPlayer::errorOccurred, this,
        [this](QMediaPlayer::Error, const QString &message){ status->setText(message); });
    connect(&exporter, &ClipExporter::statusChanged, this, [this](const QString &message) {
        status->setText(message);
        markDoneButton->setEnabled(!exporter.isBusy());
        trashButton->setEnabled(!exporter.isBusy());
        closeClipButton->setEnabled(!exporter.isBusy());
    });
    connect(&exporter, &ClipExporter::mp4Unsupported, this, [this]{
        QMessageBox box(QMessageBox::Information, "MP4 cannot carry this track",
            "A selected track cannot be copied into MP4. Save the same range as MKV to keep all tracks.",
            QMessageBox::Cancel, this);
        auto *retry = box.addButton("Save as MKV", QMessageBox::AcceptRole);
        box.exec();
        if (box.clickedButton() == retry) saveClip(destination.chopped(4), true);
    });
    refresh();
}
