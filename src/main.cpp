#include "artifact.h"
#include "audio.h"
#include "avm2.h"
#include "display.h"
#include "library.h"
#include "logger.h"
#include "runnable.h"
#include "session.h"
#include "worker.h"
#include "worker_client.h"
#include <QActionGroup>
#include <QApplication>
#include <QAudioOutput>
#include <QAudioDecoder>
#include <QAudioBuffer>
#include <QAudioFormat>
#include <QBuffer>
#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMediaPlayer>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QStatusBar>
#include <QSettings>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <iostream>
#include <map>
using namespace nsr;
static QUrl audioSourceUrl(const QString &format, const QString &prefix) {
    const auto suffix = format == "MP3" ? "mp3" : format == "WAV" || format == "ADPCM" ? "wav" :
                        format == "FLAC" ? "flac" : format == "MIDI" ? "mid" :
                        format.startsWith("Nellymoser") ? "nelly" : format == "Speex" ? "spx" : "wav";
    return QUrl(prefix + "." + suffix);
}
class Window : public QMainWindow {
    Session session;
    SwfLibrary library{QDir::currentPath(), QCoreApplication::applicationDirPath()};
    QtDisplaySurface *canvas = new QtDisplaySurface;
    QLabel *banner = new QLabel;
    QLabel *info = new QLabel;
    QTreeWidget *assets = new QTreeWidget;
    QPlainTextEdit *log = new QPlainTextEdit;
    QTimer timer;
    QElapsedTimer clock;
    QAction *play = nullptr, *step = nullptr, *save = nullptr, *restart = nullptr,
            *closeFile = nullptr, *preview = nullptr;
    int selected = -1;
    bool previewing = false;
    QMediaPlayer player;
    QAudioOutput audio;
    QBuffer audioBuffer;
    QVector<QMediaPlayer *> previewChannels;
    QVector<QAudioOutput *> previewOutputs;
    QVector<QBuffer *> previewBuffers;
    QHash<int, QVector<QMediaPlayer *>> runtimeChannels;
    WorkerClient worker;
    GameArtifactManager artifacts;
    QImage workerFrame;

  public:
    Window() {
        setWindowTitle("Native SWF Runner — development build");
        resize(1120, 800);
        setAcceptDrops(true);
        auto root = new QWidget;
        auto layout = new QVBoxLayout(root);
        layout->setContentsMargins(16, 12, 16, 12);
        layout->setSpacing(10);
        auto heading = new QLabel("NATIVE SWF RUNNER");
        heading->setStyleSheet("font-size: 19px; font-weight: 700; color: #dce9ff;");
        layout->addWidget(heading);
        banner->setWordWrap(true);
        banner->setStyleSheet(
            "background: #1c293b; padding: 10px; border-radius: 6px; color: #c3d7f2;");
        layout->addWidget(banner);
        layout->addWidget(canvas, 1);
        info->setStyleSheet("color: #8c9eb7; padding: 4px;");
        layout->addWidget(info);
        setCentralWidget(root);
        auto file = menuBar()->addMenu("&File");
        auto open = file->addAction("&Open SWF…");
        open->setShortcut(QKeySequence::Open);
        connect(open, &QAction::triggered, this, [this] {
            auto path = QFileDialog::getOpenFileName(this, "Open a SWF", {},
                                                     "Flash movies (*.swf);;All files (*)");
            if (!path.isEmpty())
                load(path);
        });
        closeFile = file->addAction("&Close SWF");
        closeFile->setShortcut(QKeySequence("Ctrl+W"));
        connect(closeFile, &QAction::triggered, this, [this] {
            stopSound();
            worker.stop();
            workerFrame = {};
            session.close();
            selected = -1;
            previewing = false;
            showLibrary();
            log->clear();
            refresh();
        });
        file->addSeparator();
        auto quit = file->addAction("E&xit");
        quit->setShortcut(QKeySequence::Quit);
        connect(quit, &QAction::triggered, this, &QWidget::close);
        auto emulation = menuBar()->addMenu("&Run");
        play = emulation->addAction("Pause / resume");
        play->setShortcut(Qt::Key_Space);
        connect(play, &QAction::triggered, this, [this] {
            if (session.paused)
                session.resume();
            else
                session.pause();
            worker.send({{"command", session.paused ? "pause" : "resume"}});
            clock.restart();
            refresh();
        });
        step = emulation->addAction("Next frame");
        step->setShortcut(Qt::Key_N);
        connect(step, &QAction::triggered, this, [this] {
            session.pause();
            ++session.tick;
            worker.send({{"command", "tick"}, {"seconds", 1.0 / 50.0}});
            refresh();
        });
        restart = emulation->addAction("Restart and recompile");
        restart->setShortcut(QKeySequence("Ctrl+R"));
        connect(restart, &QAction::triggered, this, [this] {
            if (session.movie)
                load(session.movie->path);
        });
        preview = emulation->addAction("Preview timeline without scripts");
        connect(preview, &QAction::triggered, this, [this] {
            selected = -1;
            previewing = true;
            session.resume();
            clock.restart();
            refresh();
        });
        auto states = menuBar()->addMenu("&States");
        save = states->addAction("Save state…");
        save->setShortcut(Qt::Key_F5);
        connect(save, &QAction::triggered, this, [this] {
            auto path = QFileDialog::getSaveFileName(this, "Save timeline state", {},
                                                     "Runner state (*.nsstate)");
            if (!path.isEmpty())
                guard([&] {
                    session.save(path);
                    worker.send({{"command", "save"}, {"path", path}});
                    statusBar()->showMessage("State saved. No compiled code was written.", 5000);
                });
        });
        auto restore = states->addAction("Load state…");
        restore->setShortcut(Qt::Key_F8);
        connect(restore, &QAction::triggered, this, [this] {
            auto path =
                QFileDialog::getOpenFileName(this, "Restore state", {}, "Runner state (*.nsstate)");
            if (!path.isEmpty())
                guard([&] {
                    session.restore(path);
                    worker.send({{"command", "restore"}, {"path", path}});
                    stopSound();
                    selected = -1;
                    previewing = false;
                    populate();
                    clock.restart();
                    refresh();
                });
        });
        auto options = menuBar()->addMenu("&Options");
        auto fileLogging = options->addAction("Write log file…");
        fileLogging->setCheckable(true);
        connect(fileLogging, &QAction::toggled, this, [this, fileLogging](bool enabled) {
            auto logger = Logger::global();
            if (!enabled) {
                logger.closeFile();
                statusBar()->showMessage("File logging disabled", 3000);
                return;
            }
            auto path =
                QFileDialog::getSaveFileName(this, "Write runner log", "native-swf-runner.log",
                                             "Log files (*.log);;All files (*)");
            if (path.isEmpty() || !logger.setFile(path.toStdString())) {
                fileLogging->blockSignals(true);
                fileLogging->setChecked(false);
                fileLogging->blockSignals(false);
                QMessageBox::warning(this, "Logging", "The log file could not be opened.");
                return;
            }
            logger.info("file logging enabled: " + path.toStdString());
        });
        auto resolution = options->addAction("Render resolution…");
        connect(resolution, &QAction::triggered, this, [this] {
            QDialog d(this);
            d.setWindowTitle("Internal render resolution");
            QFormLayout form(&d);
            QSpinBox w, h;
            w.setRange(64, 4096);
            h.setRange(64, 4096);
            w.setValue(session.resolution.width());
            h.setValue(session.resolution.height());
            form.addRow("Width", &w);
            form.addRow("Height", &h);
            QLabel explanation("The window scales this image independently.\nChanging window size "
                               "does not change these values.");
            form.addRow(&explanation);
            QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            form.addRow(&buttons);
            connect(&buttons, &QDialogButtonBox::accepted, &d, &QDialog::accept);
            connect(&buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
            if (d.exec() == QDialog::Accepted) {
                session.resolution = {w.value(), h.value()};
                refresh();
            }
        });
        auto speeds = options->addMenu("Speed");
        auto group = new QActionGroup(this);
        for (double speed : {.25, .5, 1., 1.5, 2., 4.}) {
            auto a = speeds->addAction(QString::number(speed) + "×");
            a->setCheckable(true);
            a->setChecked(speed == 1);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, speed] {
                session.speed = speed;
                refresh();
            });
        }
        connect(speeds, &QMenu::aboutToShow, this, [this, group] {
            for (auto a : group->actions())
                a->setChecked(a->text() == QString::number(session.speed) + "×");
        });
        auto help = menuBar()->addMenu("&Help");
        auto tutorial = help->addAction("How to use the runner");
        connect(tutorial, &QAction::triggered, this, [this] {
            QMessageBox::information(
                this, "Runner tutorial",
                "1. File → Open SWF, or drop a local SWF onto the window.\n2. Each open/restart "
                "creates a fresh in-memory compiler. There is no compilation cache.\n3. Supported "
                "movies play automatically. Space pauses; N advances one frame.\n4. Options → "
                "Render resolution controls internal pixels independently of window size. Speed "
                "changes timeline progression.\n5. F5 saves supported timeline state; F8 reloads "
                "the SWF, recompiles, verifies its hash, and restores state.\n6. Unsupported games "
                "stay paused. Inspect their assets or choose Run → Preview timeline without "
                "scripts. This preview is not gameplay.\n\nThis development build implements an "
                "incremental Flash object model and event system. Save-state restoration covers "
                "the runtime objects and queues currently represented; unsupported methods remain "
                "visible in diagnostics.");
        });
        auto about = help->addAction("About");
        connect(about, &QAction::triggered, this, [this] {
            QMessageBox::about(
                this, "About Native SWF Runner",
                "Native SWF Runner 0.1 — development build\n\nC++ / Qt interface, FlashLite SWF "
                "library, LLVM in-memory native compiler.\n\nFlashLite contains modified "
                "Lightspark decompression code © Alessandro Pignotti, LGPL-3.0-or-later. Full "
                "notices and license texts are included in the project.\n\nNo Lightspark player, "
                "browser plugins, networking, or interpreter is linked.\n\nBubble Tanks gameplay "
                "is not yet supported. This build provides asset inspection and limited "
                "timeline/ActionScript execution.");
        });
        auto toolbar = addToolBar("Playback");
        toolbar->setMovable(false);
        toolbar->addAction(open);
        toolbar->addSeparator();
        toolbar->addAction(play);
        toolbar->addAction(step);
        toolbar->addAction(restart);
        auto dock = new QDockWidget("SWF assets", this);
        assets->setHeaderLabels({"ID / type", "Details"});
        assets->setColumnWidth(0, 120);
        dock->setWidget(assets);
        dock->setMinimumWidth(280);
        addDockWidget(Qt::RightDockWidgetArea, dock);
        connect(assets, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *item, int) {
            if (!session.movie) {
                auto path = item->data(0, Qt::UserRole).toString();
                if (!path.isEmpty()) {
                    if (item->parent())
                        QSettings().setValue("library/lastFolder",
                                             item->parent()->text(0));
                    ensureLibraryThumbnail(item, path);
                    load(path);
                }
                return;
            }
            stopSound();
            selected = item->data(0, Qt::UserRole).toInt();
            previewing = true;
            session.pause();
            if (session.movie->sounds.contains(selected)) {
                auto &sound = session.movie->sounds[selected];
                playSoundPreview(sound);
            }
            refresh();
        });
        connect(assets, &QTreeWidget::itemExpanded, this, [](QTreeWidgetItem *item) {
            if (item && !item->text(0).isEmpty())
                QSettings().setValue("library/lastFolder", item->text(0));
        });
        auto diagnostics = new QDockWidget("Compatibility and native compilation", this);
        log->setReadOnly(true);
        log->setMaximumBlockCount(5000);
        diagnostics->setWidget(log);
        addDockWidget(Qt::BottomDockWidgetArea, diagnostics);
        resizeDocks({diagnostics}, {150}, Qt::Vertical);
        auto logger = Logger::global();
        logger.setMinimum(LogLevel::Debug);
        logger.setSink([this](const LogRecord &record) {
            const auto line =
                QString("[%1]%2 %3")
                    .arg(logLevelName(record.level))
                    .arg(record.scope.empty()
                             ? QString()
                             : QString(" [%1]").arg(QString::fromStdString(record.scope)))
                    .arg(QString::fromStdString(record.message));
            log->appendPlainText(line);
            statusBar()->showMessage(line, 5000);
        });
        canvas->setInputHandler([this](const QString &type, int x, int y, bool pressed) {
            const auto mapped = canvas->framePoint({x, y});
            session.enqueueInput({type, mapped.x(), mapped.y(), pressed});
            worker.send({{"command", "input"},
                         {"event", type},
                         {"x", mapped.x()},
                         {"y", mapped.y()},
                         {"pressed", pressed}});
            Logger::global().scoped("input").debug(type.toStdString() + " " +
                                                   (pressed ? "down" : "up"));
        });
        player.setAudioOutput(&audio);
        audio.setVolume(.65);
        connect(&player, &QMediaPlayer::errorOccurred, this,
                [this](QMediaPlayer::Error, const QString &error) {
                    log->appendPlainText("Audio preview: " + error);
                });
        connect(&timer, &QTimer::timeout, this, [this] {
            auto dt = clock.restart() / 1000.;
            auto previous = session.tick;
            session.advance(dt);
            if (worker.needsRestart() && session.movie && !previewing) {
                Logger::global().scoped("worker").warn("restarting exited worker");
                worker.restart();
            }
            if (worker.running())
                worker.send({{"command", "tick"}, {"seconds", dt}});
            if (previous != session.tick)
                refresh();
        });
        timer.setTimerType(Qt::PreciseTimer);
        timer.start(16);
        clock.start();
        refresh();
        showLibrary();
    }
    void stopSound() {
        player.stop();
        player.setSource(QUrl());
        audioBuffer.close();
        audioBuffer.setData(QByteArray());
        for (auto *channel : previewChannels)
            channel->stop();
        previewChannels.clear();
        previewOutputs.clear();
        previewBuffers.clear();
        runtimeChannels.clear();
    }
    void handleRuntimeSound(const QJsonObject &event) {
        const auto assetId = event["asset"].toInt();
        const auto isStream = event["stream"].toBool();
        const auto action = event["action"].toString();
        if (!session.movie || (isStream ? session.movie->streamSounds.isEmpty()
                                       : !session.movie->sounds.contains(assetId)))
            return;
        if (action == "stop") {
            for (auto *channel : runtimeChannels.value(assetId))
                channel->stop();
            runtimeChannels.remove(assetId);
            return;
        }
        if (action == "transform") {
            for (auto *channel : runtimeChannels.value(assetId))
                if (auto *output = channel->audioOutput())
                    output->setVolume(std::clamp(event["volume"].toDouble(), 0., 1.));
            return;
        }
        if (action != "start")
            return;
        const auto &sound = isStream ? session.movie->streamSounds.front()
                                     : session.movie->sounds[assetId];
        if (!isPlayableSoundFormat(sound.format))
            return;
        const auto payload = audioPayload(sound);
        auto *channel = createAudioPlayer(payload, audioSourceUrl(sound.format, "runtime"),
                                           std::clamp(event["volume"].toDouble(1.), 0., 1.),
                                           isStream ? -1 : assetId);
        if (!channel)
            return;
        connect(channel, &QMediaPlayer::errorOccurred, this,
                [this, sound, assetId](QMediaPlayer::Error, const QString &error) {
                    Logger::global().scoped("audio").warn(error.toStdString());
                    decodeToWav(sound, [this, assetId](const QByteArray &wav, const QString &error) {
                        if (!wav.isEmpty()) {
                            if (auto *fallback = createAudioPlayer(wav, QUrl("runtime-fallback.wav"), 1., assetId))
                                fallback->play();
                        }
                        if (!error.isEmpty())
                            Logger::global().scoped("audio").warn(error.toStdString());
                    });
                });
        channel->play();
    }
    QMediaPlayer *createAudioPlayer(const QByteArray &payload, const QUrl &source,
                                    double volume, int assetId = -1) {
        if (payload.isEmpty())
            return nullptr;
        auto *channel = new QMediaPlayer(this);
        auto *output = new QAudioOutput(this);
        auto *buffer = new QBuffer(this);
        output->setVolume(volume);
        buffer->setData(payload);
        buffer->open(QIODevice::ReadOnly);
        channel->setAudioOutput(output);
        channel->setSourceDevice(buffer, source);
        previewChannels.push_back(channel);
        previewOutputs.push_back(output);
        previewBuffers.push_back(buffer);
        if (assetId >= 0)
            runtimeChannels[assetId].push_back(channel);
        return channel;
    }
    void decodeToWav(const Sound &sound, std::function<void(const QByteArray &, const QString &)> done) {
        if (sound.data.isEmpty()) {
            done({}, QStringLiteral("audio payload is empty"));
            return;
        }
        auto *decoder = new QAudioDecoder(this);
        auto *source = new QBuffer(this);
        source->setData(sound.data);
        source->open(QIODevice::ReadOnly);
        auto pcm = std::make_shared<QByteArray>();
        auto format = std::make_shared<QAudioFormat>();
        QObject::connect(decoder, &QAudioDecoder::bufferReady, this, [decoder, pcm, format] {
            const auto buffer = decoder->read();
            if (!buffer.isValid())
                return;
            if (format->sampleFormat() == QAudioFormat::Unknown)
                *format = buffer.format();
            pcm->append(buffer.constData<char>(), buffer.byteCount());
        });
        QObject::connect(decoder, &QAudioDecoder::finished, this, [this, decoder, source, pcm, format, done] {
            Sound decoded;
            decoded.format = QStringLiteral("PCM LE");
            decoded.rate = format->sampleRate();
            decoded.channels = uint8_t(format->channelCount());
            decoded.bits = format->sampleFormat() == QAudioFormat::UInt8 ? 8 :
                           format->sampleFormat() == QAudioFormat::Int16 ? 16 : 0;
            decoded.data = *pcm;
            if (decoded.bits == 0 || decoded.channels == 0 || decoded.rate <= 0.) {
                done({}, QStringLiteral("decoder returned an unsupported sample format"));
            } else {
                const auto wav = makePcmWave(decoded);
                done(wav, wav.isEmpty() ? QStringLiteral("decoded PCM could not be wrapped as WAV")
                                        : QString());
            }
            decoder->deleteLater();
            source->deleteLater();
        });
        QObject::connect(decoder,
                         static_cast<void (QAudioDecoder::*)(QAudioDecoder::Error)>(&QAudioDecoder::error),
                         this, [decoder, source, done](QAudioDecoder::Error) {
                             done({}, decoder->errorString());
                             decoder->deleteLater();
                             source->deleteLater();
                         });
        decoder->setSourceDevice(source);
        decoder->start();
    }
    void playSoundPreview(const Sound &sound) {
        if (!isPlayableSoundFormat(sound.format)) {
            log->appendPlainText("Audio preview: unsupported SWF codec " + sound.format);
            return;
        }
        auto *channel = createAudioPlayer(audioPayload(sound), audioSourceUrl(sound.format, "memory"),
                                          .65);
        if (!channel)
            return;
        connect(channel, &QMediaPlayer::errorOccurred, this,
                [this, sound](QMediaPlayer::Error, const QString &error) {
                    log->appendPlainText("Audio preview: " + error);
                    decodeToWav(sound, [this](const QByteArray &wav, const QString &decodeError) {
                        if (!wav.isEmpty()) {
                            auto *fallback = createAudioPlayer(wav, QUrl("fallback.wav"), .65);
                            if (fallback)
                                fallback->play();
                        } else if (!decodeError.isEmpty()) {
                            log->appendPlainText("Audio fallback: " + decodeError);
                        }
                    });
                });
        channel->play();
    }
    template <class F> void guard(F f) {
        try {
            f();
        } catch (const std::exception &e) {
            QMessageBox::warning(this, "Runner", QString::fromUtf8(e.what()));
        }
    }
    void load(const QString &path) {
        guard([&] {
            statusBar()->showMessage("Loading SWF and compiling supported methods into memory…");
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
            session.open(path);
            const auto workerExecutable =
                artifacts.ensure(path, QCoreApplication::applicationFilePath());
            if (workerExecutable.isEmpty())
                fail("Unable to build the cached worker executable.");
            worker.start(
                workerExecutable, path,
                [this](const QImage &frame, uint64_t tick) {
                    workerFrame = frame;
                    session.tick = tick;
                    canvas->present(frame);
                },
                [this](const QString &status) {
                    Logger::global().scoped("worker").debug(status.toStdString());
                },
                [this](const QJsonObject &event) {
                    handleRuntimeSound(event);
                });
            stopSound();
            selected = -1;
            workerFrame = {};
            previewing = false;
            populate();
            clock.restart();
            refresh();
        });
    }
    void showLibrary() {
        assets->clear();
        assets->setHeaderLabels({"SWF library", "Location"});
        const auto entries = library.entries();
        QHash<QString, QTreeWidgetItem *> folders;
        const auto lastFolder = QSettings().value("library/lastFolder", "(root)").toString();
        for (const auto &entry : entries) {
            auto folder = folders.value(entry.folder);
            if (!folder) {
                folder = new QTreeWidgetItem(assets, {entry.folder, "folder"});
                folder->setExpanded(entry.folder == lastFolder);
                folders.insert(entry.folder, folder);
            }
            auto item = new QTreeWidgetItem(folder,
                                            {QFileInfo(entry.path).completeBaseName(), entry.path});
            item->setData(0, Qt::UserRole, entry.path);
            // Prefer an explicitly supplied sidecar icon. The title-frame
            // thumbnail fallback is generated when the movie is opened, so
            // browsing a large archive does not parse every SWF at startup.
            const auto info = QFileInfo(entry.path);
            const QStringList iconCandidates = {
                info.path() + "/" + info.completeBaseName() + ".png",
                info.path() + "/" + info.completeBaseName() + ".jpg",
                info.path() + "/icon.png"};
            for (const auto &iconPath : iconCandidates)
                if (QFileInfo::exists(iconPath)) {
                    item->setIcon(0, QIcon(iconPath));
                    break;
                }
        }
        if (entries.isEmpty()) {
            auto item = new QTreeWidgetItem(assets, {"No local SWFs found", "Drop files in SWFs/"});
            item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
        }
    }
    void ensureLibraryThumbnail(QTreeWidgetItem *item, const QString &path) {
        if (!item || !item->icon(0).isNull())
            return;
        try {
            auto movie = Movie::load(path);
            const auto image = movie->render(0, {96, 72});
            if (!image.isNull())
                item->setIcon(0, QIcon(QPixmap::fromImage(
                    image.scaled(96, 72, Qt::KeepAspectRatio, Qt::SmoothTransformation))));
        } catch (const std::exception &error) {
            Logger::global().scoped("library.thumbnail").debug(
                path.toStdString() + ": " + error.what());
        }
    }
    void populate() {
        assets->clear();
        if (!session.movie) {
            showLibrary();
            return;
        }
        for (auto &a : session.movie->assets) {
            auto item =
                new QTreeWidgetItem(assets, {QString("%1 · %2").arg(a.id).arg(a.kind), a.detail});
            item->setData(0, Qt::UserRole, a.id);
        }
        log->setPlainText(
            session.movie->summary() +
            QString("\nNative methods: %1 compiled / %2 interpreted / %3 rejected\nCompilation is "
                    "memory-only and "
                    "is recreated on every open, restart, and restore.\n\n")
                .arg(session.compilation.compiled)
                .arg(session.compilation.interpreted)
                .arg(session.compilation.rejected) +
            (session.compilation.coverageReport().isEmpty()
                 ? QString()
                 : QString("\nRejection coverage:\n") +
                       session.compilation.coverageReport().join('\n') + "\n") +
            session.movie->warnings.join('\n') + "\n" + session.compilation.diagnostics.join('\n'));
        setWindowTitle(QFileInfo(session.movie->path).fileName() + " — Native SWF Runner");
    }
    void refresh() {
        bool loaded = bool(session.movie);
        bool running = loaded && (session.playable || previewing);
        play->setEnabled(running);
        step->setEnabled(running);
        save->setEnabled(loaded && session.paused && !previewing);
        restart->setEnabled(loaded);
        closeFile->setEnabled(loaded);
        preview->setEnabled(loaded);
        if (!loaded) {
            banner->setText("Open a SWF • Fresh compilation each run • No compiled-code cache");
            info->setText("Development build · Drop a local SWF here");
            canvas->showMessage("Open a SWF to begin");
            setWindowTitle("Native SWF Runner — development build");
        } else {
            banner->setText(
                previewing
                    ? "ASSET / TIMELINE PREVIEW — scripts are not running; this is not gameplay."
                : session.playable ? "Supported movie • Native compilation complete • " +
                                         QString(session.paused ? "Paused" : "Running")
                                   : "PLAYBACK NOT SUPPORTED YET — inspect assets or preview the "
                                     "timeline. See compatibility details below.");
            info->setText(QString("Frame %1 • %2× speed • Render %3 × %4 • %5 native methods")
                              .arg(session.tick)
                              .arg(session.speed)
                              .arg(session.resolution.width())
                              .arg(session.resolution.height())
                              .arg(session.compilation.compiled));
            if (session.playable || previewing)
                canvas->present(
                    workerFrame.isNull()
                        ? session.renderFrame(session.resolution, selected)
                        : workerFrame);
            else
                canvas->showMessage("This SWF needs Flash features that are not implemented "
                                    "yet.\n\nDouble-click an asset to inspect it.");
        }
        statusBar()->showMessage(loaded ? session.movie->path : "Ready");
    }
    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e->mimeData()->hasUrls() && e->mimeData()->urls().size() == 1 &&
            e->mimeData()->urls()[0].isLocalFile())
            e->acceptProposedAction();
    }
    void dropEvent(QDropEvent *e) override {
        if (e->mimeData()->hasUrls() && e->mimeData()->urls()[0].isLocalFile())
            load(e->mimeData()->urls()[0].toLocalFile());
    }
};
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("Native SWF Runner");
    if (argc >= 3 && QString(argv[1]) == "--worker")
        return nsr::runWorker(argc, argv);
    if (argc >= 4 && QString(argv[1]) == "--make-runnable") {
        try {
            const auto swf = QString::fromLocal8Bit(argv[2]);
            auto movie = Movie::load(swf);
            RunnableManifest manifest;
            manifest.swfPath = QFileInfo(swf).absoluteFilePath();
            manifest.swfSha256 = QByteArray::fromHex(movie->hash);
            manifest.target = QSysInfo::buildAbi();
            manifest.compiler = "NativeSwfRunner transient native compiler";
            manifest.write(QString::fromLocal8Bit(argv[3]));
            std::cout << "Wrote runnable manifest " << argv[3] << "\n";
            return 0;
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    if (argc >= 3 && QString(argv[1]) == "--inspect") {
        bool parsable = false;
        try {
            auto inspectLogger = Logger::global();
            inspectLogger.setMinimum(qEnvironmentVariableIsSet("NSR_TRACE_INPUT") ||
                                             qEnvironmentVariableIsSet("NSR_TRACE_PROVIDER")
                                         ? LogLevel::Debug
                                         : LogLevel::Info);
            inspectLogger.setSink([](const LogRecord &record) {
                std::cerr << '[' << logLevelName(record.level) << ']'
                          << (record.scope.empty() ? "" : " [" + record.scope + "]") << ' '
                          << record.message << '\n';
            });
            Session s;
            s.open(QString::fromLocal8Bit(argv[2]));
            parsable = true;
            if (qEnvironmentVariableIsSet("NSR_TRACE_LINKAGE")) {
                const QSet<QString> targets{
                    "_-fX", "_-Et", "_-8d", "_-Ef", "_-c-", "_-8y", "_-Hf",
                    "_-6F", "_-Ol", "SpriteLayer2", "SpriteLayer3", "SpriteLayer4"};
                /** Preserve unqualified class names; trim only an actual namespace. */
                const auto shortName = [](const QString &name) {
                    const auto separator = name.lastIndexOf("::");
                    return separator >= 0 ? name.mid(separator + 2) : name;
                };
                for (size_t block = 0; block < s.movie->abc.size(); ++block)
                    for (const auto &klass : s.movie->abc[block].classInfo)
                        if (targets.contains(shortName(klass.name)))
                            inspectLogger.scoped("movie.linkage").debug(
                                "ABC class block=" + std::to_string(block) + " name=" +
                                klass.name.toStdString());
                for (size_t block = 0; block < s.movie->abc.size(); ++block) {
                    for (const auto &name : s.movie->abc[block].classNames)
                        if (targets.contains(shortName(name)))
                            inspectLogger.scoped("movie.linkage").debug(
                                "ABC class-name block=" + std::to_string(block) + " name=" +
                                name.toStdString());
                    for (const auto &name : s.movie->abc[block].scriptTraits)
                        if (targets.contains(shortName(name)))
                            inspectLogger.scoped("movie.linkage").debug(
                                "ABC script-trait block=" + std::to_string(block) + " name=" +
                                name.toStdString());
                }
                for (auto it = s.movie->symbolClasses.cbegin();
                     it != s.movie->symbolClasses.cend(); ++it)
                    if (targets.contains(shortName(it.value())))
                        inspectLogger.scoped("movie.linkage").debug(
                            "SymbolClass id=" + std::to_string(it.key()) + " name=" +
                            it.value().toStdString());
                for (auto it = s.movie->imports.cbegin(); it != s.movie->imports.cend(); ++it)
                    for (auto symbol = it.value().cbegin(); symbol != it.value().cend(); ++symbol)
                        if (targets.contains(shortName(symbol.value())))
                            inspectLogger.scoped("movie.linkage").debug(
                                "ImportAssets url=" + it.key().toStdString() + " id=" +
                                std::to_string(symbol.key()) + " name=" + symbol.value().toStdString());
                for (auto it = s.movie->exports.cbegin(); it != s.movie->exports.cend(); ++it)
                    if (targets.contains(it.value()))
                        inspectLogger.scoped("movie.linkage").debug(
                            "ExportAssets id=" + std::to_string(it.key()) + " name=" +
                            it.value().toStdString());
                for (auto it = s.movie->binaryData.cbegin(); it != s.movie->binaryData.cend(); ++it)
                    inspectLogger.scoped("movie.linkage").debug(
                        "BinaryData id=" + std::to_string(it.key()) + " bytes=" +
                        std::to_string(it.value().size()) + " prefix=" +
                        it.value().left(16).toHex().toStdString());
            }
            const auto artifact = GameArtifactManager().inspect(QString::fromLocal8Bit(argv[2]));
            std::cout << s.movie->summary().toStdString()
                      << "\nNative methods: " << s.compilation.compiled << " / interpreted "
                      << s.compilation.interpreted << " / rejected " << s.compilation.rejected
                      << "\nCapability: " << s.capabilityState().toStdString() << '\n';
            std::cout << "Compilation plan: " << (artifact.codeCurrent ? "validated" : "missing/stale")
                      << '\n';
            auto buttonLogger = inspectLogger.scoped("swf.buttons");
            buttonLogger.info("button assets=" + std::to_string(s.movie->buttonAssets.size()) +
                              " action sets=" + std::to_string(s.movie->buttonActionSets.size()));
            for (auto it = s.movie->buttonActionSets.cbegin();
                 it != s.movie->buttonActionSets.cend(); ++it) {
                for (const auto &set : it.value()) {
                    if (set.keyCode >= 0)
                        buttonLogger.info("button " + std::to_string(it.key()) +
                                          " keyCode=" + std::to_string(set.keyCode) +
                                          " flags=0x" +
                                          QString::number(set.eventFlags, 16).toStdString());
                }
            }
            std::optional<long long> firstOpcodeMs = s.firstOpcodeLookupMs();
            for (const auto &line : s.compilation.coverageReport())
                std::cout << "Coverage: " << line.toStdString() << '\n';
            bool startupProbeDiagnosticPrinted = false;
            for (size_t i = 0; i < s.movie->abc.size(); ++i) {
                const auto &abc = s.movie->abc[i];
                std::cout << "ABC " << i << ": " << abc.classes << " classes, "
                          << abc.scripts.size() << " scripts, " << abc.methods.size()
                          << " methods, " << abc.bodies.size() << " bodies\n";
                for (size_t n = 0; n < std::min<size_t>(abc.classNames.size(), 40); ++n)
                    std::cout << "  class: " << abc.classNames[n].toStdString() << '\n';
                for (size_t n = 0; n < std::min<size_t>(abc.scriptTraits.size(), 40); ++n)
                    std::cout << "  script trait: " << abc.scriptTraits[n].toStdString() << '\n';
                for (size_t n = 0; n < std::min<size_t>(abc.classInfo.size(), 12); ++n) {
                    const auto &klass = abc.classInfo[n];
                    std::cout << "  class info: " << klass.name.toStdString() << " extends "
                              << klass.base.toStdString() << " (instance "
                              << klass.instanceInitializer << ", class " << klass.classInitializer
                              << ", traits "
                              << klass.instanceTraits.size() + klass.classTraits.size() << ")\n";
                }
                std::map<unsigned, size_t> startupOpcodes;
                for (auto method : abc.scripts) {
                    auto body = std::find_if(
                        abc.bodies.begin(), abc.bodies.end(),
                        [method](const Body &candidate) { return candidate.method == method; });
                    if (body != abc.bodies.end())
                        for (auto byte : body->code)
                            ++startupOpcodes[static_cast<unsigned char>(byte)];
                }
                std::cout << "  startup opcodes:";
                size_t shown = 0;
                for (const auto &[opcode, count] : startupOpcodes) {
                    if (shown++ >= 24)
                        break;
                    std::cout << " 0x" << std::hex << opcode << std::dec << "=" << count;
                }
                std::cout << '\n';
                if (!abc.scripts.empty()) {
                    size_t passed = 0, failed = 0;
                    size_t deferred = 0;
                    constexpr size_t startupProbeLimit = 256;
                    constexpr uint64_t startupInstructionBudget = 100000;
                    std::string firstFailure;
                    for (auto method : abc.scripts) {
                        if (passed + failed >= startupProbeLimit)
                            break;
                        auto startup = std::find_if(
                            abc.bodies.begin(), abc.bodies.end(),
                            [method](const Body &candidate) { return candidate.method == method; });
                        if (startup == abc.bodies.end())
                            continue;
                        try {
                            Avm2Interpreter interpreter(abc);
                            interpreter.setExecutionStart(s.executionStart);
                            interpreter.run(*startup, {}, {}, startupInstructionBudget);
                            if (const auto elapsed = interpreter.firstOpcodeLookupMs();
                                elapsed && (!firstOpcodeMs || *elapsed < *firstOpcodeMs))
                                firstOpcodeMs = elapsed;
                            ++passed;
                        } catch (const std::exception &error) {
                            const std::string reason = error.what();
                            // A startup probe has no event arguments or
                            // instance receiver. Stack underflows and
                            // unresolved super names are therefore commonly
                            // deferred callback bodies, not malformed startup
                            // code. Keep them lazy and out of the actionable
                            // probe-failure count while retaining a logger
                            // trace for debugging.
                            if (reason.find("operand stack underflow") != std::string::npos ||
                                reason.find("Invalid AVM2 super ") != std::string::npos) {
                                ++deferred;
                                inspectLogger.scoped("avm2.startup").debug(
                                    "deferred probe method " + std::to_string(method) + ": " +
                                    reason);
                            } else {
                                ++failed;
                                if (firstFailure.empty())
                                    firstFailure = reason;
                            }
                        }
                    }
                    // Successful probes are routine and should not become
                    // corpus diagnostics. Keep output for failures and for
                    // a genuinely exhausted bound so scan hits represent
                    // actionable startup problems.
                    if ((failed || passed >= startupProbeLimit) && !startupProbeDiagnosticPrinted) {
                        startupProbeDiagnosticPrinted = true;
                        inspectLogger.scoped("avm2.startup").warn(
                            "startup probes: " + std::to_string(passed) + " completed, " +
                            std::to_string(failed) + " failed (limit " +
                            std::to_string(startupProbeLimit) + ", budget " +
                            std::to_string(startupInstructionBudget) + ")" +
                            (firstFailure.empty() ? "" : " (first: " + firstFailure + ")"));
                    }
                }
            }
            if (firstOpcodeMs)
                std::cout << "First opcode lookup: " << *firstOpcodeMs << " ms\n";
            for (auto &w : s.movie->warnings)
                std::cout << w.toStdString() << '\n';
            for (auto &diagnostic : s.compilation.diagnostics)
                std::cout << "compile: " << diagnostic.toStdString() << '\n';
            if (argc >= 4) {
                int asset = -1;
                if (argc >= 5) {
                    bool ok = false;
                    asset = QString::fromLocal8Bit(argv[4]).toInt(&ok);
                    if (!ok || asset < 0)
                        fail("Inspection render asset must be a non-negative character ID");
                }
                uint64_t renderTick = 0;
                if (argc >= 6) {
                    bool ok = false;
                    const auto requested = QString::fromLocal8Bit(argv[5]).toULongLong(&ok);
                    if (!ok || requested > 1000000)
                        fail("Inspection render tick must be from 0 through 1000000");
                    renderTick = requested;
                }
                auto image = asset < 0 ? s.movie->render(renderTick, {650, 550})
                                       : s.movie->render(renderTick, {650, 550}, asset);
                if (!image.save(QString::fromLocal8Bit(argv[3])))
                    fail("Failed to save inspection render");
            }
            std::cout << "Parsable: yes\n";
            return 0;
        } catch (const std::exception &e) {
            std::cout << "Parsable: " << (parsable ? "yes" : "no") << '\n';
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    if ((argc >= 3 && QString(argv[1]) == "--benchmark") ||
        (argc >= 4 && QString(argv[1]) == "--debug-frames")) {
        try {
            const auto mode = QString::fromLocal8Bit(argv[1]);
            int frames = 120;
            QString source;
            if (mode == "--debug-frames") {
                bool ok = false;
                frames = QString::fromLocal8Bit(argv[2]).toInt(&ok);
                if (!ok || frames < 0 || frames > 1000000)
                    fail("--debug-frames requires a frame count from 0 through 1000000");
                source = QString::fromLocal8Bit(argv[3]);
            } else {
                source = QString::fromLocal8Bit(argv[2]);
                if (argc >= 4) {
                    bool ok = false;
                    const auto requested = QString::fromLocal8Bit(argv[3]).toInt(&ok);
                    if (!ok || requested < 0 || requested > 1000000)
                        fail("--benchmark frame count must be from 0 through 1000000");
                    frames = requested;
                }
            }
            Session s;
            s.open(source);
            const auto initialDigest = s.debugStateDigest();
            QElapsedTimer timer;
            timer.start();
            for (int i = 0; i < frames; ++i) {
                s.resume();
                s.advance(1. / 50.);
                if (s.movie)
                    s.renderFrame(s.resolution);
            }
            const auto elapsed = timer.elapsed();
            std::cout << (mode == "--debug-frames" ? "Debug frames: " : "Benchmark: ")
                      << frames << " requested, tick " << s.tick << " in " << elapsed << " ms"
                      << (frames ? " (" + std::to_string(elapsed / double(frames)) + " ms/frame)"
                                 : "")
                      << " state=" << initialDigest.toStdString() << "->"
                      << s.debugStateDigest().toStdString() << "\n";
            return 0;
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    app.setStyle("Fusion");
    app.setStyleSheet(
        "QMainWindow,QDialog { background:#111827; color:#dce6f3; } QWidget { font-size:13px; } "
        "QMenuBar,QMenu,QToolBar,QStatusBar,QDockWidget { background:#192233; color:#dce6f3; } "
        "QMenu::item:selected { background:#314566; } QTreeWidget,QPlainTextEdit { "
        "background:#101827; color:#c5d4e7; border:1px solid #2c3a50; } QHeaderView::section { "
        "background:#223047; color:#c5d4e7; padding:6px; border:0; } QTreeWidget::item:selected { "
        "background:#305275; } QToolButton { color:#dce6f3; padding:8px; } QToolButton:disabled { "
        "color:#657187; }");
    Window w;
    w.show();
    if (argc >= 2) {
        auto input = QString::fromLocal8Bit(argv[1]);
        if (QFileInfo(input).suffix().compare("nsr-run", Qt::CaseInsensitive) == 0) {
            try {
                const auto manifest = RunnableManifest::read(input);
                const auto swf = manifest.resolveSwf(input);
                if (swf.isEmpty())
                    fail("The runnable's original SWF is missing.");
                QFile source(swf);
                if (!source.open(QIODevice::ReadOnly))
                    fail(source.errorString());
                const auto hash =
                    QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
                if (hash != manifest.swfSha256)
                    fail("The runnable's original SWF has changed.");
                input = swf;
            } catch (const std::exception &e) {
                QMessageBox::critical(&w, "Runnable", QString::fromUtf8(e.what()));
                input.clear();
            }
        }
        if (!input.isEmpty())
            QTimer::singleShot(0, &w, [&, input] { w.load(input); });
    }
    if (qEnvironmentVariableIsSet("NSR_SCREENSHOT"))
        QTimer::singleShot(1500, &w,
                           [&] { w.grab().save(qEnvironmentVariable("NSR_SCREENSHOT")); });
    if (qEnvironmentVariableIsSet("NSR_SMOKE_TEST"))
        QTimer::singleShot(2000, &app, &QApplication::quit);
    return app.exec();
}
