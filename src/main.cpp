#include "artifact.h"
#include "audio.h"
#include "avm2.h"
#include "display.h"
#include "library.h"
#include "logger.h"
#include "runnable.h"
#include "runtime_audio_mixer.h"
#include "avm_session.h"
#include "worker.h"
#include "worker_client.h"
#include <QActionGroup>
#include <QApplication>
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
#include <QEvent>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QMenu>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QStatusBar>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <QVBoxLayout>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
using namespace nsr;
enum class RunnerState { Idle = 0, Running = 1, Paused = 2 };
class Window : public QMainWindow {
    AvmSession session;
    bool compileNative = true;
    SwfLibrary library{QDir::currentPath(), QCoreApplication::applicationDirPath()};
    QtDisplaySurface *canvas = new QtDisplaySurface;
    QLabel *banner = new QLabel;
    QLabel *info = new QLabel;
    QLabel *inputRecordingStatus = new QLabel;
    QTreeWidget *assets = new QTreeWidget;
    QPlainTextEdit *log = new QPlainTextEdit;
    QTimer timer;
    QElapsedTimer clock;
    QAction *play = nullptr, *stepForward = nullptr, *recordInputs = nullptr,
            *save = nullptr, *restart = nullptr,
            *closeFile = nullptr, *preview = nullptr, *fullScreen = nullptr;
    QAction *loadStateAction = nullptr;
    QAction *statusBarAction = nullptr;
    QMenu *scaleModeMenu = nullptr, *qualityMenu = nullptr;
    QActionGroup *scaleModeGroup = nullptr, *qualityGroup = nullptr;
    QAction *letterboxAction = nullptr, *forceScaleModeAction = nullptr;
    DisplayScaleMode displayScaleMode = DisplayScaleMode::ZoomToFit;
    bool displayLetterbox = true;
    bool forceScaleMode = false;
    int selected = -1;
    int currentStateSlot = 1;
    bool previewing = false;
    QString inputRecordingPath;
    QString lastRecordedInput;
    bool statusBarForcedForInputRecording = false;
    bool canvasWantsFocus = true;
    bool autoPauseOnFocusLoss = true;
    QHash<QWidget *, bool> fullScreenWidgetVisibility;
    RunnerState runnerState = RunnerState::Idle;
    std::unique_ptr<RuntimeAudioMixer> runtimeMixer;
    QHash<int, quint64> runtimeAudioDecodeGeneration;
    quint64 runtimeAudioDecodeEpoch = 0;
    quint64 runtimeAudioMovieEpoch = 0;
    WorkerClient worker;
    GameArtifactManager artifacts;
    QImage workerFrame;
    bool workerFrameReady = false;
    bool workerMouseMovePending = false;
    bool workerMouseCoordinatesPhysical = false;
    int workerMouseX = 0;
    int workerMouseY = 0;

    void updateInputRecordingStatus() {
        const bool recording = !inputRecordingPath.isEmpty();
        if (recording && !statusBar()->isVisible()) {
            statusBarForcedForInputRecording = true;
            statusBar()->show();
        } else if (!recording && statusBarForcedForInputRecording) {
            statusBarForcedForInputRecording = false;
            statusBar()->hide();
        }
        if (statusBarAction) {
            const auto signalsWereBlocked = statusBarAction->blockSignals(true);
            statusBarAction->setChecked(statusBar()->isVisible());
            statusBarAction->setEnabled(!recording);
            statusBarAction->blockSignals(signalsWereBlocked);
        }
        if (recordInputs) {
            recordInputs->setEnabled(bool(session.movie));
            recordInputs->setChecked(recording);
            recordInputs->setText(recording ? QStringLiteral("Stop Recording Inputs")
                                            : QStringLiteral("Record Inputs…"));
            recordInputs->setToolTip(
                recording ? QStringLiteral("Stop recording input events for this run")
                          : QStringLiteral("Restart this SWF and record each input by frame"));
        }
        if (!inputRecordingStatus)
            return;
        inputRecordingStatus->setVisible(recording);
        if (!recording) {
            inputRecordingStatus->clear();
            inputRecordingStatus->setToolTip({});
            return;
        }
        const auto fileName = QFileInfo(inputRecordingPath).fileName();
        const auto latest = lastRecordedInput.isEmpty()
                                ? QStringLiteral("waiting for input")
                                : lastRecordedInput;
        inputRecordingStatus->setText(
            QStringLiteral("● Recording to %1 · %2").arg(fileName, latest));
        inputRecordingStatus->setToolTip(
            QStringLiteral("Input recording is active for this run.\nFile: %1\nLast input: %2")
                .arg(QFileInfo(inputRecordingPath).absoluteFilePath(), latest));
    }

    void noteRecordedInput(const QJsonObject &input) {
        if (inputRecordingPath.isEmpty())
            return;
        const auto frameValue = input.value(QStringLiteral("frame"));
        const auto frame = frameValue.isString()
                               ? frameValue.toString()
                               : QString::number(quint64(frameValue.toDouble()));
        const auto event = input.value(QStringLiteral("event")).toString();
        const auto x = QString::number(input.value(QStringLiteral("x")).toDouble(), 'g', 12);
        const auto y = QString::number(input.value(QStringLiteral("y")).toDouble(), 'g', 12);
        const auto pressed = input.value(QStringLiteral("pressed")).toBool();
        lastRecordedInput = QStringLiteral("Frame %1 = %2 %3,%4 %5")
                                .arg(frame, event, x, y,
                                     pressed ? QStringLiteral("true") : QStringLiteral("false"));
        updateInputRecordingStatus();
    }

    void stopInputRecording() {
        if (inputRecordingPath.isEmpty()) {
            refresh();
            return;
        }
        const auto fileName = QFileInfo(inputRecordingPath).fileName();
        inputRecordingPath.clear();
        lastRecordedInput.clear();
        session.inputRecordPath.clear();
        worker.setInputRecordingPath({});
        statusBar()->showMessage(QStringLiteral("Input recording stopped: %1").arg(fileName),
                                 5000);
        refresh();
    }

    QString currentStatePath() const {
        if (!session.movie)
            return {};
        const auto stateDirectory =
            QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                .filePath(QStringLiteral("states"));
        const auto fileName = QFileInfo(session.movie->path).fileName() + "." +
                              QString::number(currentStateSlot) + ".sav";
        return QDir(stateDirectory).filePath(fileName);
    }

    void saveCurrentStateSlot() {
        if (!session.movie || !worker.running() || previewing)
            return;
        worker.send({{"command", "stateSlot"}, {"slot", currentStateSlot}});
        worker.send({{"command", "saveState"}});
        statusBar()->showMessage(
            QStringLiteral("Saving state to slot %1…").arg(currentStateSlot));
    }

    void loadCurrentStateSlot() {
        if (!session.movie || !worker.running() || previewing)
            return;
        const auto statePath = currentStatePath();
        if (!QFileInfo(statePath).isFile()) {
            QMessageBox::information(
                this, QStringLiteral("Load state"),
                QStringLiteral("Slot %1 is empty for this SWF.").arg(currentStateSlot));
            return;
        }
        const auto gamePath = session.movie->path;
        load(gamePath, std::nullopt, statePath);
    }

    void startInputRecording() {
        if (!session.movie) {
            refresh();
            return;
        }
        const auto gamePath = session.movie->path;
        const QFileInfo movieInfo(gamePath);
        const auto suggestedPath = movieInfo.absolutePath() + "/" + movieInfo.fileName() +
                                   QStringLiteral(".inputs.jsonl");
        const auto selectedPath = QFileDialog::getSaveFileName(
            this, QStringLiteral("Record Inputs"), suggestedPath,
            QStringLiteral("Input recordings (*.jsonl);;All files (*)"));
        if (selectedPath.isEmpty()) {
            refresh();
            return;
        }
        if (QFileInfo::exists(selectedPath) &&
            QMessageBox::question(this, QStringLiteral("Replace input recording?"),
                                  QStringLiteral("Replace the existing file?\n%1")
                                      .arg(selectedPath),
                                  QMessageBox::Yes | QMessageBox::Cancel,
                                  QMessageBox::Cancel) != QMessageBox::Yes) {
            refresh();
            return;
        }
        QFile output(selectedPath);
        if (!output.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            QMessageBox::warning(this, QStringLiteral("Input recording"), output.errorString());
            refresh();
            return;
        }
        output.close();
        if (load(gamePath, selectedPath))
            statusBar()->showMessage(
                QStringLiteral("Recording inputs for this run to %1").arg(selectedPath), 6000);
        else
            refresh();
    }

    /**
     * @brief Apply one GUI playback state to its clock, timer, and worker request gate.
     * @param state The requested idle, running, or paused state.
     * @remarks Only Running advances the GUI clock or dispatches worker requests.
     *          This does not change the worker session's AVM pause reason.
     */
    void setRunnerState(RunnerState state) {
        runnerState = state;
        if (state == RunnerState::Running) {
            clock.start();
            timer.start();
        } else {
            timer.stop();
            clock.invalidate();
        }
        worker.setPlaybackEnabled(state == RunnerState::Running && !previewing);
    }

    void updateViewSettings() {
        const bool loaded = bool(session.movie);
        if (scaleModeMenu)
            scaleModeMenu->setEnabled(loaded);
        if (letterboxAction)
            letterboxAction->setEnabled(loaded);
        if (qualityMenu)
            qualityMenu->setEnabled(loaded);
        if (scaleModeGroup)
            for (auto *action : scaleModeGroup->actions())
                action->setChecked(action->data().toInt() == int(displayScaleMode));
        if (forceScaleModeAction)
            forceScaleModeAction->setChecked(forceScaleMode);
        if (letterboxAction)
            letterboxAction->setChecked(displayLetterbox);
        if (qualityGroup && loaded)
            for (auto *action : qualityGroup->actions())
                action->setChecked(action->data().toInt() ==
                                   int(session.movie->stageQuality->mode));
    }

    void flushWorkerMouseMove() {
        if (!workerMouseMovePending)
            return;
        if (!worker.running() || previewing) {
            workerMouseMovePending = false;
            return;
        }
        workerMouseMovePending = false;
        worker.send({{"command", "input"}, {"event", "mousemove"},
                     {"x", workerMouseX}, {"y", workerMouseY}, {"pressed", false},
                     {"physicalPixels", workerMouseCoordinatesPhysical}});
    }

    void restoreCanvasFocus() {
        if (!isActiveWindow() || !canvas)
            return;
        canvasWantsFocus = true;
        canvas->setFocus(Qt::ActiveWindowFocusReason);
        session.setFocus(true);
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
            Logger::global().scoped("input.focus")
                .debug("canvas focus restored on window activation");
    }

    void pauseForFocusLoss() {
        if (!autoPauseOnFocusLoss || !session.movie ||
            (!session.playable && !previewing) || runnerState != RunnerState::Running)
            return;
        setRunnerState(RunnerState::Paused);
        refresh();
    }

  protected:
    void setRunnerFullScreen(bool enabled) {
        if (enabled && !session.movie) {
            if (fullScreen) {
                fullScreen->blockSignals(true);
                fullScreen->setChecked(false);
                fullScreen->blockSignals(false);
            }
            return;
        }
        if (enabled == isFullScreen())
            return;
        if (enabled) {
            fullScreenWidgetVisibility.clear();
            fullScreenWidgetVisibility.insert(menuBar(), menuBar()->isVisible());
            fullScreenWidgetVisibility.insert(statusBar(), statusBar()->isVisible());
            for (auto *widget : findChildren<QWidget *>())
                if (qobject_cast<QDockWidget *>(widget) || qobject_cast<QToolBar *>(widget))
                    fullScreenWidgetVisibility.insert(widget, widget->isVisible());
            menuBar()->hide();
            statusBar()->hide();
            for (auto it = fullScreenWidgetVisibility.cbegin();
                 it != fullScreenWidgetVisibility.cend(); ++it)
                if (it.key() != menuBar() && it.key() != statusBar())
                    it.key()->hide();
            showFullScreen();
        } else {
            showNormal();
            for (auto it = fullScreenWidgetVisibility.cbegin();
                 it != fullScreenWidgetVisibility.cend(); ++it)
                it.key()->setVisible(it.value());
            fullScreenWidgetVisibility.clear();
        }
        if (fullScreen) {
            fullScreen->blockSignals(true);
            fullScreen->setChecked(enabled);
            fullScreen->blockSignals(false);
        }
    }

    void changeEvent(QEvent *event) override {
        QMainWindow::changeEvent(event);
        if (event->type() == QEvent::WindowActivate)
            QTimer::singleShot(0, this, [this] { restoreCanvasFocus(); });
        else if (event->type() == QEvent::WindowStateChange && fullScreen)
            fullScreen->setChecked(isFullScreen());
        else if (event->type() == QEvent::WindowDeactivate) {
            canvasWantsFocus = false;
            session.setFocus(false);
            worker.send({{"command", "focus"}, {"focused", false}});
            pauseForFocusLoss();
        }
    }

  public:
    explicit Window(bool compileNative = true) : compileNative(compileNative) {
        autoPauseOnFocusLoss =
            QSettings().value(QStringLiteral("runner/autoPauseOnFocusLoss"), true).toBool();
        const auto savedScaleMode =
            QSettings().value(QStringLiteral("runner/scaleMode"),
                              int(DisplayScaleMode::ZoomToFit)).toInt();
        if (savedScaleMode >= int(DisplayScaleMode::Unscaled) &&
            savedScaleMode <= int(DisplayScaleMode::CropToFit))
            displayScaleMode = DisplayScaleMode(savedScaleMode);
        displayLetterbox =
            QSettings().value(QStringLiteral("runner/letterbox"), true).toBool();
        currentStateSlot =
            std::clamp(QSettings().value(QStringLiteral("runner/stateSlot"), 1).toInt(), 1, 6);
        forceScaleMode =
            QSettings().value(QStringLiteral("runner/forceScaleMode"), false).toBool();
        canvas->setScaleMode(displayScaleMode);
        canvas->setLetterbox(displayLetterbox);
        setWindowTitle("Native SWF Runner — development build");
        resize(1120, 800);
        setAcceptDrops(true);
        auto root = new QWidget;
        auto layout = new QVBoxLayout(root);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        banner->setWordWrap(true);
        banner->setStyleSheet(
            "background: #1c293b; padding: 10px; border-radius: 6px; color: #c3d7f2;");
        layout->addWidget(canvas, 1);
        info->setStyleSheet("color: #8c9eb7; padding: 4px;");
        setCentralWidget(root);
        inputRecordingStatus->setStyleSheet(
            "QLabel { color: #f0c36a; font-weight: 600; padding: 0 8px; }");
        inputRecordingStatus->setVisible(false);
        statusBar()->addPermanentWidget(inputRecordingStatus);
        auto file = menuBar()->addMenu("&File");
        auto open = file->addAction("&Open SWF…");
        open->setShortcut(QKeySequence::Open);
        connect(open, &QAction::triggered, this, [this] {
            auto path = QFileDialog::getOpenFileName(this, "Open a SWF", {},
                                                     "Flash movies (*.swf);;All files (*)");
            if (!path.isEmpty())
                load(path);
        });
        closeFile = file->addAction("&Unload game");
        closeFile->setShortcut(QKeySequence("Ctrl+U"));
        connect(closeFile, &QAction::triggered, this, [this] {
            // Unload tears the mixer down completely; load() rebuilds it.
            stopSound(false);
            worker.stop();
            workerFrame = {};
            workerFrameReady = false;
            inputRecordingPath.clear();
            lastRecordedInput.clear();
            session.close();
            setRunnerState(RunnerState::Idle);
            previewing = false;
            selected = -1;
            showLibrary();
            log->clear();
            refresh();
            canvas->showMessage(QString());
        });
        file->addSeparator();
        auto quit = file->addAction("E&xit");
        quit->setShortcut(QKeySequence::Quit);
        connect(quit, &QAction::triggered, this, &QWidget::close);
        auto view = menuBar()->addMenu("&View");
        scaleModeMenu = view->addMenu("Scale Mode");
        scaleModeGroup = new QActionGroup(this);
        scaleModeGroup->setExclusive(true);
        const std::array scaleModes{
            std::pair{QStringLiteral("Unscaled (100%)"), DisplayScaleMode::Unscaled},
            std::pair{QStringLiteral("Zoom to Fit"), DisplayScaleMode::ZoomToFit},
            std::pair{QStringLiteral("Stretch to Fit"), DisplayScaleMode::StretchToFit},
            std::pair{QStringLiteral("Crop to Fit"), DisplayScaleMode::CropToFit},
        };
        for (const auto &[label, mode] : scaleModes) {
            auto *action = scaleModeMenu->addAction(label);
            action->setCheckable(true);
            action->setData(int(mode));
            scaleModeGroup->addAction(action);
            connect(action, &QAction::triggered, this, [this, mode] {
                displayScaleMode = mode;
                QSettings().setValue(QStringLiteral("runner/scaleMode"), int(mode));
                canvas->setScaleMode(mode);
                refresh();
            });
        }
        connect(scaleModeMenu, &QMenu::aboutToShow, this, [this] { updateViewSettings(); });
        scaleModeMenu->addSeparator();
        forceScaleModeAction = scaleModeMenu->addAction("Force");
        forceScaleModeAction->setCheckable(true);
        forceScaleModeAction->setToolTip(
            "Stored preference for overriding movie Stage.scaleMode requests; that API is not implemented yet.");
        connect(forceScaleModeAction, &QAction::toggled, this, [this](bool enabled) {
            forceScaleMode = enabled;
            QSettings().setValue(QStringLiteral("runner/forceScaleMode"), enabled);
        });
        letterboxAction = view->addAction("Letterbox");
        letterboxAction->setCheckable(true);
        connect(letterboxAction, &QAction::toggled, this, [this](bool enabled) {
            displayLetterbox = enabled;
            QSettings().setValue(QStringLiteral("runner/letterbox"), enabled);
            canvas->setLetterbox(enabled);
        });
        view->addSeparator();
        fullScreen = view->addAction("Full screen");
        fullScreen->setCheckable(true);
        fullScreen->setShortcut(QKeySequence(Qt::Key_F11));
        fullScreen->setShortcutContext(Qt::WindowShortcut);
        addAction(fullScreen);
        connect(fullScreen, &QAction::triggered, this, [this](bool enabled) {
            setRunnerFullScreen(enabled);
        });
        view->addSeparator();
        qualityMenu = view->addMenu("Quality");
        qualityGroup = new QActionGroup(this);
        qualityGroup->setExclusive(true);
        const std::array qualityModes{
            StageQuality::Low,
            StageQuality::Medium,
            StageQuality::High,
            StageQuality::Best,
            StageQuality::High8x8,
            StageQuality::High8x8Linear,
            StageQuality::High16x16,
            StageQuality::High16x16Linear,
        };
        for (const auto mode : qualityModes) {
            auto *action = qualityMenu->addAction(StageQuality{mode}.displayName());
            action->setCheckable(true);
            action->setData(int(mode));
            qualityGroup->addAction(action);
            connect(action, &QAction::triggered, this, [this, mode] {
                if (!session.movie)
                    return;
                session.movie->stageQuality->set(mode);
                if (worker.running() && !previewing) {
                    worker.send({{"command", "quality"},
                                 {"quality", session.movie->stageQuality->token()}});
                    worker.send({{"command", "render"}});
                }
                updateViewSettings();
                refresh();
            });
        }
        connect(qualityMenu, &QMenu::aboutToShow, this, [this] { updateViewSettings(); });
        auto emulation = menuBar()->addMenu("&Run");
        play = emulation->addAction("Pause / resume");
        play->setShortcut(QKeySequence("Ctrl+P"));
        connect(play, &QAction::triggered, this, [this] {
            if (runnerState == RunnerState::Paused) {
                setRunnerState(RunnerState::Running);
            } else if (runnerState == RunnerState::Running) {
                setRunnerState(RunnerState::Paused);
            }
            refresh();
        });
        stepForward = emulation->addAction("Step forward");
        stepForward->setShortcut(QKeySequence("Ctrl+F"));
        stepForward->setStatusTip("Advance exactly one movie frame while paused");
        connect(stepForward, &QAction::triggered, this, [this] {
            if (!session.movie || runnerState != RunnerState::Paused)
                return;
            if (previewing) {
                session.advanceFrames(1);
                refresh();
            } else if (session.playable) {
                worker.stepFrame();
            }
        });
        recordInputs = emulation->addAction("Record Inputs…");
        recordInputs->setCheckable(true);
        recordInputs->setShortcut(QKeySequence("Ctrl+R"));
        connect(recordInputs, &QAction::triggered, this, [this](bool enabled) {
            if (enabled)
                startInputRecording();
            else
                stopInputRecording();
        });
        restart = emulation->addAction("Reload game");
        restart->setToolTip("Reload the current SWF in this runner window");
        connect(restart, &QAction::triggered, this, [this] {
            if (session.movie)
                load(session.movie->path);
        });
        preview = emulation->addAction("Preview timeline without scripts");
        connect(preview, &QAction::triggered, this, [this] {
            selected = -1;
            previewing = true;
            session.resume();
            setRunnerState(RunnerState::Running);
            refresh();
        });
        auto states = menuBar()->addMenu("&States");
        auto slotMenu = states->addMenu("Current slot");
        auto *slotGroup = new QActionGroup(this);
        slotGroup->setExclusive(true);
        for (int slot = 1; slot <= 6; ++slot) {
            auto *slotAction = slotMenu->addAction(QString::number(slot));
            slotAction->setCheckable(true);
            slotAction->setChecked(slot == currentStateSlot);
            slotGroup->addAction(slotAction);
            connect(slotAction, &QAction::triggered, this, [this, slot] {
                currentStateSlot = slot;
                QSettings().setValue(QStringLiteral("runner/stateSlot"), slot);
                refresh();
            });
        }
        save = states->addAction("Save current slot");
        save->setShortcut(QKeySequence("Ctrl+S"));
        save->setStatusTip("Save at the next frame boundary, then continue playback");
        connect(save, &QAction::triggered, this, [this] { saveCurrentStateSlot(); });
        loadStateAction = states->addAction("Load current slot");
        loadStateAction->setShortcut(QKeySequence("Ctrl+L"));
        loadStateAction->setStatusTip("Restore the current slot and resume playback");
        connect(loadStateAction, &QAction::triggered, this,
                [this] { loadCurrentStateSlot(); });
        states->addSeparator();
        auto saveAs = states->addAction("Export state…");
        saveAs->setShortcut(Qt::Key_F5);
        connect(saveAs, &QAction::triggered, this, [this] {
            auto path = QFileDialog::getSaveFileName(this, "Save timeline state", {},
                                                     "Runner state (*.nsstate)");
            if (!path.isEmpty())
                guard([&] {
                    session.save(path);
                    worker.send({{"command", "save"}, {"path", path}});
                    statusBar()->showMessage("State saved. No compiled code was written.", 5000);
                });
        });
        auto restore = states->addAction("Import state file…");
        restore->setShortcut(Qt::Key_F8);
        connect(restore, &QAction::triggered, this, [this] {
            auto path =
                QFileDialog::getOpenFileName(this, "Restore state", {}, "Runner state (*.nsstate)");
            if (!path.isEmpty())
                guard([&] {
                    session.restore(path);
                    canvas->setStageBackgroundColor(session.movie->background);
                    stopSound();
                    prepareRuntimeAudio();
                    worker.send({{"command", "restore"}, {"path", path}});
                    selected = -1;
                    previewing = false;
                    populate();
                    setRunnerState(session.playable ? RunnerState::Paused
                                                    : RunnerState::Idle);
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
        auto autoPause = options->addAction("Auto-pause on focus loss");
        autoPause->setCheckable(true);
        autoPause->setChecked(autoPauseOnFocusLoss);
        connect(autoPause, &QAction::toggled, this, [this](bool enabled) {
            autoPauseOnFocusLoss = enabled;
            QSettings().setValue(QStringLiteral("runner/autoPauseOnFocusLoss"), enabled);
            statusBar()->showMessage(enabled ? "Auto-pause on focus loss enabled"
                                             : "Auto-pause on focus loss disabled", 3000);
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
        for (double speed : {.5, 1., 2., 4., 8.}) {
            auto a = speeds->addAction(QString::number(speed) + "×");
            a->setCheckable(true);
            a->setChecked(speed == 1);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, speed] {
                session.speed = speed;
                updateRuntimeAudioSpeed(speed);
                updateTimerInterval();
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
                "1. File → Open SWF, or drop a local SWF onto the window.\n2. Reload game "
                "reopens the current movie in this runner window. Each load "
                "creates a fresh in-memory compiler. There is no compilation cache.\n3. Supported "
                "movies play automatically. Ctrl+P pauses; Ctrl+F steps one frame while paused. "
                "Run → Record Inputs restarts the current SWF and shows the recording file and "
                "latest input in the status bar. "
                "F11 toggles full screen while a game is "
                "loaded.\n4. View "
                "toggles the playback toolbar and debug panels. Options → Auto-pause on focus loss "
                "can be disabled to keep playing while the window is not focused; Options → Render "
                "resolution "
                "controls internal pixels independently of window size. Speed changes timeline "
                "progression.\n5. F5 saves supported timeline state; F8 reloads "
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
        toolbar->addAction(stepForward);
        toolbar->addAction(recordInputs);
        toolbar->addAction(restart);
        toolbar->hide();
        view->addAction(toolbar->toggleViewAction());
        auto dock = new QDockWidget("SWF assets", this);
        assets->setHeaderLabels({"ID / type", "Details"});
        assets->setColumnWidth(0, 120);
        dock->setWidget(assets);
        dock->setMinimumWidth(280);
        addDockWidget(Qt::RightDockWidgetArea, dock);
        dock->hide();
        view->addAction(dock->toggleViewAction());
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
            setRunnerState(RunnerState::Paused);
            if (session.movie->sounds.contains(selected)) {
                auto &sound = session.movie->sounds[selected];
                playSoundPreview(sound, selected);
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
        auto diagnosticPanel = new QWidget(diagnostics);
        auto diagnosticLayout = new QVBoxLayout(diagnosticPanel);
        diagnosticLayout->setContentsMargins(6, 6, 6, 6);
        diagnosticLayout->setSpacing(6);
        diagnosticLayout->addWidget(banner);
        diagnosticLayout->addWidget(info);
        diagnosticLayout->addWidget(log, 1);
        diagnostics->setWidget(diagnosticPanel);
        addDockWidget(Qt::BottomDockWidgetArea, diagnostics);
        diagnostics->hide();
        view->addAction(diagnostics->toggleViewAction());
        resizeDocks({diagnostics}, {150}, Qt::Vertical);
        view->addSeparator();
        statusBarAction = view->addAction("Status bar");
        statusBarAction->setCheckable(true);
        connect(statusBarAction, &QAction::toggled, this,
                [this](bool visible) { statusBar()->setVisible(visible); });
        statusBar()->hide();
        auto logger = Logger::global();
        const auto configuredLogLevel = qEnvironmentVariable("NSR_LOG_LEVEL").trimmed();
        logger.setMinimum(configuredLogLevel.compare(QStringLiteral("debug"),
                                                       Qt::CaseInsensitive) == 0
                              ? LogLevel::Debug
                              : LogLevel::Info);
        QDir logDirectory(QCoreApplication::applicationDirPath());
        logDirectory.cdUp();
        logDirectory.mkpath("debug-tmp");
        logger.setFile(logDirectory.filePath("debug-tmp/runner.log").toStdString());
        logger.setSink([this](const LogRecord &record) {
            const auto line =
                QString("[%1]%2 %3")
                    .arg(logLevelName(record.level))
                    .arg(record.scope.empty()
                             ? QString()
                             : QString(" [%1]").arg(QString::fromStdString(record.scope)))
                    .arg(QString::fromStdString(record.message));
            log->appendPlainText(line);
            const bool inputDiagnostic = record.scope.rfind("session.input", 0) == 0 ||
                                        record.scope.rfind("avm1.button", 0) == 0;
            if (inputDiagnostic)
                statusBar()->showMessage(line, 30000);
            else if (record.level != LogLevel::Debug)
                statusBar()->showMessage(line, 5000);
        });
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
            logger.setFile("debug-tmp/input-trace.log");
        else if (NSR_TRACE_ENABLED("NSR_TRACE_WORKER_TIMING"))
            logger.setFile("debug-tmp/worker-timing.log");
        if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
            logger.setFile("debug-tmp/audio-playback.log");
        canvas->setInputHandler([this](const QString &type, int x, int y, bool pressed,
                                       int modifiers) {
            if (runnerState != RunnerState::Running)
                return;
            const auto mapped = canvas->framePoint({x, y});
            if (!worker.running() || previewing)
                // The desktop reference frontend (../RuffleTrace/desktop/src/app.rs:283-297)
                // sends text as a separate `TextInput` event on Press. The GUI key event
                // itself carries only key identity/state; this keeps the typed character
                // (including lowercase) separate from `Key.isDown`'s legacy code.
                session.enqueueInput({type, double(mapped.x()), double(mapped.y()), pressed,
                                      modifiers, !type.startsWith("key:")});
            if ((!worker.running() || previewing) && !inputRecordingPath.isEmpty())
                noteRecordedInput(QJsonObject{
                    {"frame", QString::number(session.simulationFrameSequence)},
                    {"event", type}, {"x", mapped.x()}, {"y", mapped.y()},
                    {"pressed", pressed}});
            if (worker.running() && !previewing) {
                if (type == "mousemove") {
                    workerMouseX = mapped.x();
                    workerMouseY = mapped.y();
                    workerMouseCoordinatesPhysical = workerFrameReady;
                    workerMouseMovePending = true;
                } else {
                    flushWorkerMouseMove();
                    workerMouseMovePending = false;
                    worker.send({{"command", "input"}, {"event", type}, {"x", mapped.x()},
                                 {"y", mapped.y()}, {"pressed", pressed},
                                 {"modifiers", modifiers},
                                 {"textinput", !type.startsWith("key:")},
                                 {"physicalPixels", workerFrameReady}});
                }
                worker.requestRender();
            }
            if (type != "mousemove" && NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                Logger::global().scoped("input").debug(type.toStdString() + " " +
                                                       (pressed ? "down" : "up"));
        });
        canvas->setFocusHandler([this](bool focused) {
            if (focused) {
                canvasWantsFocus = true;
                session.setFocus(true);
                worker.send({{"command", "focus"}, {"focused", true}});
                return;
            }
            QTimer::singleShot(0, this, [this] {
                if (!isActiveWindow())
                    return;
                const auto focusWidget = QApplication::focusWidget();
                const bool canvasFocused = focusWidget == canvas ||
                                           (focusWidget && canvas->isAncestorOf(focusWidget));
                canvasWantsFocus = canvasFocused;
                session.setFocus(canvasFocused);
                worker.send({{"command", "focus"}, {"focused", canvasFocused}});
                if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                    Logger::global().scoped("input.focus")
                        .debug(canvasFocused ? "canvas focused" : "canvas focus lost");
            });
        });
        connect(qApp, &QGuiApplication::applicationStateChanged, this,
                [this](Qt::ApplicationState state) {
                    if (state != Qt::ApplicationActive) {
                        canvasWantsFocus = false;
                        session.setFocus(false);
                        worker.send({{"command", "focus"}, {"focused", false}});
                        pauseForFocusLoss();
                        return;
                    }
                    QTimer::singleShot(0, this, [this] { restoreCanvasFocus(); });
                });
        runtimeMixer = std::make_unique<RuntimeAudioMixer>(this);
        connect(&timer, &QTimer::timeout, this, [this] {
            switch (runnerState) {
            case RunnerState::Running: {
                // Paused and idle time is discarded. Every transition back
                // to Running restarts the clock before the next timer tick.
                const auto dt = clock.restart() / 1000.;
                if (worker.needsRestart() && session.movie && !previewing) {
                    Logger::global().scoped("worker").warn("restarting exited worker");
                    workerFrameReady = false;
                    workerFrame = {};
                    worker.restart();
                }
                // The worker owns gameplay; the UI never executes a duplicate
                // session. Keep the local session on its initial image until
                // the worker's first frame arrives.
                if (session.playable && !previewing && worker.running()) {
                    if (!workerFrameReady)
                        return;
                    flushWorkerMouseMove();
                    const auto frameRate = std::max(1., session.movie->swf.fps);
                    worker.advance(dt, session.speed, frameRate);
                    worker.dispatchIfIdle();
                } else {
                    const auto previous = session.tick;
                    const auto previousRenderRevision = session.renderRevision;
                    session.advance(dt);
                    if (previous != session.tick ||
                        previousRenderRevision != session.renderRevision)
                        refresh();
                }
                break;
            }
            case RunnerState::Idle:
            case RunnerState::Paused:
                break;
            }
        });
        timer.setTimerType(Qt::PreciseTimer);
        refresh();
        showLibrary();
    }
    /**
     * @brief Stop and release every sound owned by the currently loaded movie.
     * @param rebuildMixer Whether to immediately create a fresh mixer for the next movie.
     * @remarks Unload passes false so the mixer is destroyed outright; load and
     *          preview pass true. Destruction drops the sink buffer, voices and
     *          asset-id keyed PCM cache, preventing a new movie from reusing
     *          stale audio. Previews use the same output path.
     */
    void stopSound(bool rebuildMixer = true) {
        ++runtimeAudioDecodeEpoch;
        ++runtimeAudioMovieEpoch;
        runtimeAudioDecodeGeneration.clear();
        // Destruction is the unload boundary: the sink, its buffered samples,
        // every voice and the sound-id cache all belong to the old movie.
        runtimeMixer.reset();
        if (rebuildMixer)
            runtimeMixer = std::make_unique<RuntimeAudioMixer>(this);
    }
    void prepareRuntimeAudio() {
        if (!session.movie || !runtimeMixer || !runtimeMixer->available())
            return;
        constexpr qsizetype maxAssetBytes = 256 * 1024;
        constexpr qsizetype maxTotalBytes = 1024 * 1024;
        constexpr int maxAssets = 32;
        constexpr double maxSeconds = 5.;
        const auto *movie = session.movie.get();
        const auto epoch = runtimeAudioMovieEpoch;
        qsizetype totalBytes = 0;
        int queued = 0;

        const auto predecode = [this, movie, epoch, &totalBytes, &queued,
                                maxAssetBytes, maxTotalBytes, maxAssets,
                                maxSeconds](const Sound &sound, int voiceId) {
            if (sound.format != QStringLiteral("MP3") || sound.data.isEmpty() ||
                sound.data.size() > maxAssetBytes || queued >= maxAssets ||
                totalBytes + sound.data.size() > maxTotalBytes)
                return;
            quint64 sampleCount = sound.samples;
            if (!sound.streamBlocks.isEmpty()) {
                sampleCount = 0;
                for (const auto &block : sound.streamBlocks)
                    sampleCount += block.sampleCount;
            }
            if (sound.rate > 0. && sampleCount > 0 &&
                double(sampleCount) / sound.rate > maxSeconds)
                return;
            totalBytes += sound.data.size();
            ++queued;
            const auto generation = runtimeAudioDecodeGeneration.value(voiceId);
            decodeToPcm(sound, [this, movie, epoch, voiceId, generation](QVector<int16_t> pcm,
                                                                          int rate, int channels,
                                                                          const QString &error) {
                if (session.movie.get() != movie || epoch != runtimeAudioMovieEpoch ||
                    generation != runtimeAudioDecodeGeneration.value(voiceId) || !runtimeMixer)
                    return;
                if (pcm.isEmpty() || !error.isEmpty()) {
                    if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
                        Logger::global().scoped("audio").debug(
                            "warm decode unavailable voice=" + std::to_string(voiceId) +
                            (error.isEmpty() ? std::string() :
                                               " error=" + error.toStdString()));
                    return;
                }
                const auto frames = pcm.size() / std::max(1, channels);
                if (runtimeMixer->cacheDecoded(voiceId, std::move(pcm), rate, channels) &&
                    NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
                    Logger::global().scoped("audio").debug(
                        "predecoded voice=" + std::to_string(voiceId) + " frames=" +
                        std::to_string(frames) + " rate=" + std::to_string(rate));
            });
        };

        for (auto it = movie->sounds.cbegin(); it != movie->sounds.cend(); ++it)
            predecode(it.value(), int(it.key()));
        for (size_t index = 0; index < movie->streamSounds.size(); ++index)
            predecode(movie->streamSounds[index], 0x10000 + int(index));
        if (queued && NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
            Logger::global().scoped("audio").debug(
                "warming " + std::to_string(queued) + " MP3 assets bytes=" +
                std::to_string(totalBytes));
    }
    void updateRuntimeAudioSpeed(double speed) {
        const auto rate = std::clamp(speed, .05, 100.);
        if (runtimeMixer)
            runtimeMixer->setPlaybackRate(rate);
    }
    void handleRuntimeSound(const QJsonObject &event) {
        const auto assetId = event["asset"].toInt();
        const auto isStream = event["stream"].toBool();
        const auto action = event["action"].toString();
        const auto traceAudio = NSR_TRACE_ENABLED("NSR_TRACE_AUDIO");
        if (action == "stopAll") {
            ++runtimeAudioDecodeEpoch;
            runtimeAudioDecodeGeneration.clear();
            if (runtimeMixer)
                runtimeMixer->stopAll();
            return;
        }
        if (!session.movie || (isStream ? assetId < 0 ||
                                               assetId >= session.movie->streamSounds.size()
                                       : !session.movie->sounds.contains(assetId)))
            return;
        if (action == "stop") {
            const int voiceId = isStream ? 0x10000 + assetId : assetId;
            ++runtimeAudioDecodeGeneration[voiceId];
            if (runtimeMixer)
                runtimeMixer->stop(voiceId);
            return;
        }
        if (action == "transform") {
            const int voiceId = isStream ? 0x10000 + assetId : assetId;
            if (runtimeMixer)
                runtimeMixer->transform(voiceId, event["volume"].toDouble(1.),
                                        event["pan"].toDouble());
            return;
        }
        if (action != "start")
            return;
        const int voiceId = isStream ? 0x10000 + assetId : assetId;
        Sound resumedStream;
        const Sound *sound = nullptr;
        bool resumeFromLaterBlock = false;
        if (isStream) {
            resumedStream = session.movie->streamSounds[assetId];
            if (event.contains("streamStartFrame")) {
                const auto startFrame = uint64_t(std::max(0., event["streamStartFrame"].toDouble()));
                if (resumedStream.firstStreamBlockFrame &&
                    startFrame > *resumedStream.firstStreamBlockFrame) {
                    resumeFromLaterBlock = true;
                    resumedStream.data.clear();
                    resumedStream.streamBlocks.clear();
                    resumedStream.samples = 0;
                    for (const auto &block : session.movie->streamSounds[assetId].streamBlocks) {
                        if (block.frame < startFrame)
                            continue;
                        resumedStream.streamBlocks.push_back(block);
                        resumedStream.data.append(block.data);
                        resumedStream.samples += block.sampleCount;
                    }
                    if (resumedStream.streamBlocks.isEmpty())
                        return;
                    resumedStream.firstStreamBlockFrame = startFrame;
                }
            }
            sound = &resumedStream;
        } else {
            sound = &session.movie->sounds[assetId];
        }
        if (!isPlayableSoundFormat(sound->format))
            return;
        if (resumeFromLaterBlock) {
            // A predecode of the whole segment must not win a race with this
            // suffix. The existing voices retain their shared source while the
            // cache is replaced for the resumed stream.
            ++runtimeAudioDecodeGeneration[voiceId];
            if (runtimeMixer)
                runtimeMixer->forgetSource(voiceId);
        }
        SoundEvent request;
        request.action = action;
        request.assetId = uint16_t(assetId);
        if (isStream && event.contains("streamStartFrame"))
            request.streamStartFrame = uint64_t(std::max(0., event["streamStartFrame"].toDouble()));
        request.position = event["position"].toDouble();
        request.volume = event["volume"].toDouble(1.);
        request.pan = event["pan"].toDouble();
        request.syncNoMultiple = event["syncNoMultiple"].toBool();
        request.hasInPoint = event["hasInPoint"].toBool();
        request.inPoint = uint32_t(std::max(0., event["inPoint"].toDouble()));
        request.hasOutPoint = event["hasOutPoint"].toBool();
        request.outPoint = uint32_t(std::max(0., event["outPoint"].toDouble()));
        request.hasLoops = event["hasLoops"].toBool();
        request.loopCount = uint16_t(std::clamp(event["loopCount"].toInt(), 0, 65535));
        for (const auto &value : event["envelopePositions44"].toArray())
            request.envelopePositions44.push_back(
                uint32_t(std::max(0., value.toDouble())));
        for (const auto &value : event["envelopeLeftLevels"].toArray())
            request.envelopeLeftLevels.push_back(
                uint16_t(std::clamp(value.toInt(), 0, 65535)));
        for (const auto &value : event["envelopeRightLevels"].toArray())
            request.envelopeRightLevels.push_back(
                uint16_t(std::clamp(value.toInt(), 0, 65535)));
        if (runtimeMixer && runtimeMixer->supports(*sound)) {
            runtimeMixer->start(request, *sound, voiceId);
            return;
        }
        if (runtimeMixer && runtimeMixer->available()) {
            if (runtimeMixer->startCached(request, voiceId))
                return;
            const auto movie = session.movie.get();
            const auto epoch = runtimeAudioDecodeEpoch;
            const auto generation = runtimeAudioDecodeGeneration.value(voiceId);
            if (traceAudio)
                Logger::global().scoped("audio").debug(
                    "decode for mixer asset=" + std::to_string(assetId) + " stream=" +
                    std::to_string(isStream ? 1 : 0) + " format=" +
                    sound->format.toStdString());
            decodeToPcm(*sound, [this, movie, request, voiceId, epoch, generation,
                                assetId, traceAudio](QVector<int16_t> pcm, int rate,
                                                     int channels, const QString &error) {
                if (session.movie.get() != movie || !runtimeMixer ||
                    epoch != runtimeAudioDecodeEpoch ||
                    generation != runtimeAudioDecodeGeneration.value(voiceId))
                    return;
                if (pcm.isEmpty() || !error.isEmpty()) {
                    Logger::global().scoped("audio").warn(
                        "could not decode asset=" + std::to_string(assetId) +
                        " for shared mixer: " +
                        (error.isEmpty() ? std::string("decoder returned no samples")
                                         : error.toStdString()));
                    return;
                }
                const auto frames = pcm.size() / std::max(1, channels);
                runtimeMixer->startDecoded(request, voiceId, std::move(pcm), rate, channels);
                if (traceAudio)
                    Logger::global().scoped("audio").debug(
                        "decoded asset=" + std::to_string(assetId) + " PCM frames=" +
                        std::to_string(frames));
            });
        }
        return;
    }

    void decodeToPcm(const Sound &sound,
                     std::function<void(QVector<int16_t>, int, int, const QString &)> done) {
        if (sound.data.isEmpty()) {
            done({}, 0, 0, QStringLiteral("audio payload is empty"));
            return;
        }
        auto *decoder = new QAudioDecoder(this);
        auto *source = new QBuffer(this);
        source->setData(sound.data);
        source->open(QIODevice::ReadOnly);
        auto pcm = std::make_shared<QVector<int16_t>>();
        auto outputRate = std::make_shared<int>(0);
        auto outputChannels = std::make_shared<int>(0);
        auto decodeError = std::make_shared<QString>();
        auto completed = std::make_shared<bool>(false);
        QObject::connect(decoder, &QAudioDecoder::bufferReady, this,
                         [decoder, pcm, outputRate, outputChannels, decodeError] {
            const auto buffer = decoder->read();
            if (!buffer.isValid() || buffer.frameCount() <= 0)
                return;
            const auto format = buffer.format();
            const auto channels = format.channelCount();
            if (format.sampleRate() <= 0 || channels <= 0 ||
                format.sampleFormat() == QAudioFormat::Unknown) {
                *decodeError = QStringLiteral("decoder returned an unsupported PCM format");
                return;
            }
            const int targetChannels = channels == 1 ? 1 : 2;
            if ((*outputRate && *outputRate != format.sampleRate()) ||
                (*outputChannels && *outputChannels != targetChannels)) {
                *decodeError = QStringLiteral("decoder changed PCM format between buffers");
                return;
            }
            *outputRate = format.sampleRate();
            *outputChannels = targetChannels;
            const auto frames = buffer.frameCount();
            const auto sample = [&format, &buffer](qint64 index, bool &ok) -> int16_t {
                switch (format.sampleFormat()) {
                case QAudioFormat::UInt8:
                    return int16_t((int(buffer.constData<uint8_t>()[index]) - 128) << 8);
                case QAudioFormat::Int16:
                    return buffer.constData<int16_t>()[index];
                case QAudioFormat::Int32:
                    return int16_t(buffer.constData<int32_t>()[index] >> 16);
                case QAudioFormat::Float:
                    return int16_t(std::lrint(std::clamp(
                        double(buffer.constData<float>()[index]), -1., 1.) * 32767.));
                default:
                    ok = false;
                    return 0;
                }
            };
            bool ok = true;
            for (qint64 frame = 0; frame < frames && ok; ++frame) {
                if (channels == 1) {
                    pcm->push_back(sample(frame, ok));
                } else {
                    int left = 0, right = 0, leftCount = 0, rightCount = 0;
                    for (int channel = 0; channel < channels; ++channel) {
                        const auto value = int(sample(frame * channels + channel, ok));
                        if (channel % 2 == 0) {
                            left += value;
                            ++leftCount;
                        } else {
                            right += value;
                            ++rightCount;
                        }
                    }
                    if (ok) {
                        pcm->push_back(int16_t(left / std::max(1, leftCount)));
                        pcm->push_back(int16_t(right / std::max(1, rightCount)));
                    }
                }
            }
            if (!ok)
                *decodeError = QStringLiteral("decoder returned an unsupported PCM sample type");
        });
        QObject::connect(decoder, &QAudioDecoder::finished, this,
                         [decoder, source, pcm, outputRate, outputChannels, decodeError,
                          completed, done] {
            if (!*completed) {
                *completed = true;
                done(std::move(*pcm), *outputRate, *outputChannels, *decodeError);
            }
            decoder->deleteLater();
            source->deleteLater();
        });
        QObject::connect(decoder,
                         static_cast<void (QAudioDecoder::*)(QAudioDecoder::Error)>(
                             &QAudioDecoder::error),
                         this, [decoder, source, decodeError, completed, done](QAudioDecoder::Error) {
            if (!*completed) {
                *completed = true;
                *decodeError = decoder->errorString();
                done({}, 0, 0, *decodeError);
            }
            decoder->deleteLater();
            source->deleteLater();
        });
        decoder->setSourceDevice(source);
        decoder->start();
    }

    void playSoundPreview(const Sound &sound, int assetId) {
        if (!isPlayableSoundFormat(sound.format)) {
            log->appendPlainText("Audio preview: unsupported SWF codec " + sound.format);
            return;
        }
        if (!runtimeMixer || !runtimeMixer->available()) {
            log->appendPlainText("Audio preview: shared mixer is unavailable");
            return;
        }
        SoundEvent request;
        request.action = QStringLiteral("start");
        request.assetId = uint16_t(assetId);
        request.volume = .65;
        const int voiceId = 0x20000 + assetId;
        if (runtimeMixer->supports(sound)) {
            runtimeMixer->start(request, sound, voiceId);
            return;
        }
        const auto movie = session.movie.get();
        const auto epoch = runtimeAudioDecodeEpoch;
        decodeToPcm(sound, [this, request, voiceId, movie, epoch](QVector<int16_t> pcm,
                                                                  int rate, int channels,
                                                                  const QString &error) {
            if (session.movie.get() != movie || !runtimeMixer ||
                epoch != runtimeAudioDecodeEpoch)
                return;
            if (pcm.isEmpty() || !error.isEmpty()) {
                log->appendPlainText("Audio preview: " +
                                     (error.isEmpty() ? QStringLiteral("decoder returned no samples")
                                                      : error));
                return;
            }
            runtimeMixer->startDecoded(request, voiceId, std::move(pcm), rate, channels);
        });
    }
    template <class F> void guard(F f) {
        try {
            f();
        } catch (const std::exception &e) {
            QMessageBox::warning(this, "Runner", QString::fromUtf8(e.what()));
        }
    }
    bool load(const QString &path,
              std::optional<QString> inputRecordPathOverride = std::nullopt,
              std::optional<QString> stateFileOverride = std::nullopt) {
        // Reload can pass session.movie->path directly. AvmSession::open replaces
        // that Movie on success, so retain a value copy before opening it.
        const QString gamePath = path;
        bool loaded = false;
        guard([&] {
            statusBar()->showMessage(compileNative
                                         ? "Loading SWF and compiling supported methods into memory…"
                                         : "Loading SWF through the interpreter (-nocompile)…");
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
            session.open(gamePath, compileNative);
            inputRecordingPath = inputRecordPathOverride.value_or(
                qEnvironmentVariable("NSR_RECORD_INPUT"));
            session.inputRecordPath = inputRecordingPath;
            lastRecordedInput.clear();
            canvas->setStageBackgroundColor(session.movie->background);
            previewing = false;
            // Clear the previous movie's audio before the new worker can emit
            // its first sound events.
            stopSound();
            prepareRuntimeAudio();
            updateTimerInterval();
            setRunnerState(session.playable ? RunnerState::Running : RunnerState::Idle);
            if (!session.playable) {
                // A refused movie must tell the user why it will not load/play:
                // the parser's rejection warning when there is one, otherwise the
                // pause reason the session recorded.
                const auto reason = session.movie->warnings.isEmpty()
                    ? QStringLiteral("unsupported content (%1)")
                          .arg(session.pauseReason == PauseReason::Unsupported
                                  ? QStringLiteral("unsupported")
                                  : QStringLiteral("paused by the runner"))
                    : session.movie->warnings.last();
                QMessageBox::warning(this, "Runner",
                    QStringLiteral("The movie was refused: %1").arg(reason));
            }
            const auto workerExecutable =
                artifacts.ensure(gamePath, QCoreApplication::applicationFilePath());
            if (workerExecutable.isEmpty())
                fail("Unable to build the cached worker executable.");
            workerFrame = {};
            workerFrameReady = false;
            workerMouseMovePending = false;
            worker.start(
                workerExecutable, gamePath,
                [this](const QImage &frame, uint64_t tick, uint16_t pointerButtonTarget) {
                    workerFrame = frame;
                    workerFrameReady = true;
                    session.tick = tick;
                    canvas->setInteractivePointer(pointerButtonTarget != 0);
                    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                        Logger::global()
                            .scoped("worker.frames")
                            .debug(QStringLiteral("present tick=%1 size=%2x%3")
                                       .arg(tick)
                                       .arg(frame.width())
                                       .arg(frame.height())
                                       .toStdString());
                    refresh();
                },
                [this](const QString &status) {
            if (status.startsWith("stream-stop:")) {
                bool ok = false;
                const auto assetId = status.mid(QStringLiteral("stream-stop:").size())
                                         .toInt(&ok);
                if (ok && assetId >= 0 && session.movie &&
                    assetId < session.movie->streamSounds.size()) {
                    const auto voiceId = 0x10000 + assetId;
                    ++runtimeAudioDecodeGeneration[voiceId];
                    if (runtimeMixer)
                        runtimeMixer->stop(voiceId);
                }
            } else if (status.startsWith("fullscreen:")) {
                setRunnerFullScreen(status.mid(QStringLiteral("fullscreen:").size()) == "1");
            } else if (status.startsWith("quality:")) {
                if (session.movie) {
                    const auto mode =
                        StageQuality::parse(status.mid(QStringLiteral("quality:").size()));
                    if (mode) {
                        session.movie->stageQuality->set(*mode);
                        updateViewSettings();
                    }
                }
            } else if (status.startsWith("state-saved:")) {
                statusBar()->showMessage(
                    QStringLiteral("State saved: %1")
                        .arg(status.mid(QStringLiteral("state-saved:").size())),
                    5000);
            } else if (status.startsWith("worker-error:")) {
                statusBar()->showMessage(
                    QStringLiteral("Worker: %1")
                        .arg(status.mid(QStringLiteral("worker-error:").size())),
                    8000);
            } else if (status.startsWith("advanced:")) {
                const auto fields = status.split(':');
                if (fields.size() >= 3) {
                    session.tick = fields[1].toULongLong();
                    session.paused = fields[2] == "1";
                    if (fields.size() >= 4)
                        session.simulationFrameSequence = fields[3].toULongLong();
                }
                    } else if (status != "input-accepted") {
                        Logger::global().scoped("worker").debug(status.toStdString());
                    }
                },
                [this](const QJsonObject &event) {
                    handleRuntimeSound(event);
                }, compileNative,
                1., stateFileOverride, std::nullopt, inputRecordPathOverride,
                [this](const QJsonObject &input) { noteRecordedInput(input); });
            worker.setPlaybackEnabled(runnerState == RunnerState::Running && !previewing);
            selected = -1;
            populate();
            refresh();
            loaded = true;
        });
        return loaded;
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
        updateViewSettings();
        updateInputRecordingStatus();
        bool running = loaded && (session.playable || previewing);
        play->setEnabled(running);
        stepForward->setEnabled(loaded && runnerState == RunnerState::Paused &&
                                (previewing || worker.running()));
        save->setText(QStringLiteral("Save current slot (%1)").arg(currentStateSlot));
        loadStateAction->setText(QStringLiteral("Load current slot (%1)").arg(currentStateSlot));
        save->setEnabled(loaded && worker.running() && !previewing);
        loadStateAction->setEnabled(loaded && worker.running() && !previewing);
        restart->setEnabled(loaded);
        closeFile->setEnabled(loaded);
        preview->setEnabled(loaded);
        if (!loaded) {
            canvas->setPausedOverlay(false);
            canvas->setInteractivePointer(false);
            banner->setText("Open a SWF • Fresh compilation each run • No compiled-code cache");
            info->setText("Development build · Drop a local SWF here");
            canvas->showMessage("Open a SWF to begin");
            setWindowTitle("Native SWF Runner — development build");
        } else {
            canvas->setPausedOverlay(runnerState == RunnerState::Paused && session.playable);
            if (!worker.running())
                canvas->setInteractivePointer(!previewing && session.playable &&
                                              session.pointerButtonTarget != 0);
            const auto playbackState =
                runnerState == RunnerState::Running
                    ? QStringLiteral("Running")
                    : runnerState == RunnerState::Paused ? QStringLiteral("Paused")
                                                         : QStringLiteral("Idle");
            banner->setText(
                previewing
                    ? "ASSET / TIMELINE PREVIEW — scripts are not running; this is not gameplay."
                : session.playable ? "Supported movie • Native compilation complete • " +
                                         playbackState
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
    void updateTimerInterval() {
        // This is only the wall-clock sampling cadence. AvmSession::advance scales
        // elapsed simulation time by the selected speed and catches up every
        // due movie frame before the worker renders.
        const auto frameRate = session.movie ? session.movie->swf.fps : 0.;
        timer.setInterval(playbackTimerIntervalMs(frameRate, session.speed));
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
static void printCommandLineHelp() {
    std::cout
        << "Native SWF Runner\n"
        << "Usage:\n"
        << "  native-swf-runner [movie.swf]\n"
        << "  native-swf-runner --worker movie.swf [--stateFile path] [--stateDir directory] "
           "[--routeFile path] [--routeDir directory]\n"
        << "  native-swf-runner --inspect movie.swf [render.png [asset|root [tick]]]\n"
        << "  native-swf-runner --benchmark movie.swf [frames]\n"
        << "  native-swf-runner --debug-frames frames movie.swf [render.png]\n"
        << "  native-swf-runner --make-runnable movie.swf output.nsr-run\n"
        << "  native-swf-runner --help | -h\n\n"
        << "Options:\n"
        << "  -nocompile  Disable native compilation for this run.\n"
        << "  -h, --help  Show this help and exit without opening the GUI.\n"
        << "\nWith no movie path, open the SWF library window. The default benchmark\n"
        << "frame count is 120; debug-frames accepts 0 through 1000000 frames.\n";
}

int main(int argc, char **argv) {
    bool compileNative = true;
    QVector<char *> filteredArguments;
    filteredArguments.reserve(argc);
    filteredArguments.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        const auto argument = QString::fromLocal8Bit(argv[i]);
        if (argument == "--help" || argument == "-h") {
            printCommandLineHelp();
            return 0;
        }
        if (argument == "-nocompile")
            compileNative = false;
        else
            filteredArguments.push_back(argv[i]);
    }
    argc = filteredArguments.size();
    argv = filteredArguments.data();
    QApplication app(argc, argv);
    QApplication::setApplicationName("Native SWF Runner");
    // Debug tool: NSR_DUMP_SWF names the file the decoded structure is written
    // to. The movie arrives the same way the probe driver passes it (`--worker
    // <movie>`), so one invocation serves both the dump and a normal worker run.
    if (qEnvironmentVariableIsSet("NSR_DUMP_SWF")) {
        QString moviePath;
        if (argc >= 3 && QString(argv[1]) == QStringLiteral("--worker"))
            moviePath = QString::fromLocal8Bit(argv[2]);
        else if (argc >= 2)
            moviePath = QString::fromLocal8Bit(argv[1]);
        if (!moviePath.isEmpty()) {
            try {
                auto movie = Movie::load(moviePath);
                const auto requested = qEnvironmentVariable("NSR_DUMP_SWF");
                const auto destination = requested == QStringLiteral("1") || requested.isEmpty()
                                             ? QFileInfo(moviePath).absoluteFilePath() +
                                                   QStringLiteral(".dump.txt")
                                             : requested;
                QFile file(destination);
                if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    std::cerr << "Cannot write structure dump " << destination.toStdString() << '\n';
                    return 1;
                }
                const auto text = movie->structureDump();
                file.write(text.toUtf8());
                file.close();
                std::cout << "Wrote SWF structure dump " << destination.toStdString()
                          << " (" << text.size() << " chars)\n";
                return 0;
            } catch (const std::exception &e) {
                std::cerr << e.what() << '\n';
                return 1;
            }
        }
    }
    if (argc >= 3 && QString(argv[1]) == "--worker")
        return nsr::runWorker(argc, argv, compileNative);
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
            inspectLogger.setMinimum(NSR_TRACE_ENABLED("NSR_TRACE_INPUT") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_PROVIDER") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_METHOD") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_METHOD_CLASS") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_METHOD_ABC") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_CALLS") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_TRAITS") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_MORPH") ||
                                             NSR_TRACE_ENABLED("NSR_TRACE_SHAPE")
                                         ? LogLevel::Debug
                                         : LogLevel::Info);
            inspectLogger.setSink([](const LogRecord &record) {
                std::cerr << '[' << logLevelName(record.level) << ']'
                          << (record.scope.empty() ? "" : " [" + record.scope + "]") << ' '
                          << record.message << '\n';
            });
            AvmSession s;
            s.open(QString::fromLocal8Bit(argv[2]), compileNative);
            parsable = true;
            if (NSR_TRACE_ENABLED("NSR_TRACE_LINKAGE")) {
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
                    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT")) {
                        QStringList records;
                        for (const auto &record : set.records) {
                            auto description = QStringLiteral("%1@%2[%3]")
                                                   .arg(record.opcode, 2, 16, QLatin1Char('0'))
                                                   .arg(record.offset)
                                                   .arg(record.payload.size());
                            if (!record.payload.isEmpty())
                                description += QStringLiteral("{") +
                                               QString::fromLatin1(record.payload.toHex()) +
                                               QStringLiteral("}");
                            if (record.schemaApplied)
                                description += record.schemaDefined && record.available
                                                   ? QStringLiteral("=available")
                                                   : QStringLiteral("=blocked");
                            records.push_back(description);
                        }
                        buttonLogger.debug(
                            "button " + std::to_string(it.key()) + " condition=0x" +
                            QString::number(set.conditionFlags, 16).toStdString() +
                            " eventMask=" + std::to_string(set.eventFlags) +
                            " records=" + records.join(',').toStdString());
                    }
                }
            }
            auto clipLogger = inspectLogger.scoped("swf.clip-actions");
            for (auto it = s.movie->clipActionSets.cbegin();
                 it != s.movie->clipActionSets.cend(); ++it)
                for (const auto &set : it.value())
                    if (set.keyCode >= 0)
                        clipLogger.info("character " + std::to_string(it.key()) +
                                        " keyCode=" + std::to_string(set.keyCode) +
                                        " eventMask=" + std::to_string(set.eventFlags) +
                                        " actions=" + std::to_string(set.records.size()));
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_SCHEMA")) {
                std::array<size_t, 256> uses{};
                std::array<bool, 256> outsideSchema{};
                const auto collect = [&uses, &outsideSchema](
                                         const QVector<ActionRecord> &records) {
                    for (const auto &record : records) {
                        ++uses[record.opcode];
                        outsideSchema[record.opcode] |=
                            record.schemaApplied && (!record.schemaDefined || !record.available);
                    }
                };
                const auto collectStream = [&s, &collect](const QByteArray &bytes) {
                    try {
                        collect(Movie::decodeActionRecords(bytes, s.movie->swf.version));
                    } catch (const std::exception &) {
                    }
                };
                for (auto it = s.movie->frameScripts.cbegin();
                     it != s.movie->frameScripts.cend(); ++it)
                    for (const auto &bytes : it.value())
                        collectStream(bytes);
                for (auto it = s.movie->initActions.cbegin();
                     it != s.movie->initActions.cend(); ++it)
                    collectStream(it.value());
                for (auto it = s.movie->sprites.cbegin(); it != s.movie->sprites.cend(); ++it)
                    for (auto frame = it->frameScripts.cbegin();
                         frame != it->frameScripts.cend(); ++frame)
                        for (const auto &bytes : frame.value())
                            collectStream(bytes);
                for (auto it = s.movie->buttonActionSets.cbegin();
                     it != s.movie->buttonActionSets.cend(); ++it)
                    for (const auto &set : it.value())
                        collect(set.records);
                for (auto it = s.movie->clipActionSets.cbegin();
                     it != s.movie->clipActionSets.cend(); ++it)
                    for (const auto &set : it.value())
                        collect(set.records);

                const auto schema = Avm1ActionSchema::forSwfVersion(s.movie->swf.version);
                QStringList listed;
                for (size_t opcode = 0; opcode < uses.size(); ++opcode) {
                    if (!uses[opcode])
                        continue;
                    const auto &definition = schema->actions[opcode];
                    listed.push_back(
                        QStringLiteral("%1:%2 x%3%4")
                            .arg(int(opcode), 2, 16, QLatin1Char('0'))
                            .arg(definition.defined ? definition.name
                                                    : QStringLiteral("unknown"))
                            .arg(uses[opcode])
                            .arg(outsideSchema[opcode] ? QStringLiteral(" [outside schema]")
                                                       : QString()));
                }
                buttonLogger.info("AVM1 used opcodes across frame, sprite, button, and clip "
                                  "actions: " + listed.join(", ").toStdString());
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
                    const auto requestedAsset = QString::fromLocal8Bit(argv[4]);
                    if (requestedAsset != QStringLiteral("root")) {
                        bool ok = false;
                        asset = requestedAsset.toInt(&ok);
                        if (!ok || asset < 0)
                            fail("Inspection render asset must be 'root' or a non-negative character ID");
                    }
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
                if (qEnvironmentVariableIsSet("NSR_PROBE_BUTTON_GRID")) {
                    bool ok = false;
                    const auto requestedStep = qEnvironmentVariableIntValue(
                        "NSR_PROBE_BUTTON_GRID", &ok);
                    const int step = ok ? std::clamp(requestedStep, 5, 100) : 20;
                    QHash<uint16_t, QPoint> firstHit;
                    for (int y = 0; y <= 550; y += step)
                        for (int x = 0; x <= 650; x += step) {
                            const auto id = s.movie->buttonAtPoint(
                                renderTick, QPointF(x, y), {650, 550});
                            if (id && !firstHit.contains(id))
                                firstHit.insert(id, QPoint(x, y));
                        }
                    QList<uint16_t> buttonIds = firstHit.keys();
                    std::sort(buttonIds.begin(), buttonIds.end());
                    for (const auto id : buttonIds) {
                        const auto point = firstHit.value(id);
                        std::cout << "Button hit probe tick=" << renderTick
                                  << " id=" << id << " firstPoint=" << point.x()
                                  << ',' << point.y() << '\n';
                    }
                }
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
            if (NSR_TRACE_ENABLED("NSR_TRACE_METHOD") ||
                NSR_TRACE_ENABLED("NSR_TRACE_CALLS") ||
                NSR_TRACE_ENABLED("NSR_TRACE_TRAITS") ||
                NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE") ||
                NSR_TRACE_ENABLED("NSR_TRACE_AVM1_DISPLAY") ||
                NSR_TRACE_ENABLED("NSR_TRACE_BUTTON_SCAN") ||
                NSR_TRACE_ENABLED("NSR_TRACE_TEXT") ||
                NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT") ||
                NSR_TIMING_ENABLED("NSR_PROFILE_FRAMES")) {
                auto traceLogger = Logger::global();
                traceLogger.setMinimum(LogLevel::Debug);
                traceLogger.setSink([](const LogRecord &record) {
                    if (record.scope == "avm2.trace" || record.scope == "session.timeline" ||
                        record.scope == "movie.timeline" || record.scope == "avm1.timeline" ||
                        record.scope == "avm1.target" || record.scope == "avm1" ||
                        record.scope == "avm1.display" || record.scope == "movie.button" ||
                        record.scope == "movie.text" || record.scope == "movie.rabbit" ||
                        record.scope == "session.rabbit" ||
                        record.scope == "session.profile" || record.scope == "movie.morph")
                        std::cerr << '[' << logLevelName(record.level) << "] ["
                                  << record.scope << "] " << record.message << '\n';
                });
            }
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
            AvmSession s;
            s.open(source, compileNative);
            if (mode == "--debug-frames" &&
                NSR_TRACE_ENABLED("NSR_DEBUG_LABEL")) {
                const auto label = NSR_TRACE_VALUE("NSR_DEBUG_LABEL");
                if (!s.gotoLabel(label, true))
                    fail(QStringLiteral("--debug-frames could not navigate to label %1")
                             .arg(label));
            }
            s.setExecutionMetricsEnabled(mode == "--benchmark");
            const auto logDebugTimelineState = [&s] {
                if (!NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
                    return;
                const auto scalars = s.debugScalarState();
                Logger::global().scoped("session.timeline").debug(
                    "debug root state sessionTick=" + std::to_string(s.tick) +
                    " currentFrame=" +
                    std::to_string(scalars.value("avm1.root.currentFrame").toDouble()) +
                    " playing=" +
                    (scalars.value("avm1.root.playing").toBool() ? "1" : "0") +
                    " paused=" + (s.paused ? "1" : "0"));
            };
            logDebugTimelineState();
            const auto initialDigest = s.debugStateDigest();
            QElapsedTimer timer;
            timer.start();
            int advancedFrames = 0;
            qint64 advanceNanoseconds = 0;
            qint64 renderNanoseconds = 0;
            for (int i = 0; i < frames; ++i) {
                if (mode == "--debug-frames" && s.paused &&
                    s.pauseReason != PauseReason::Game)
                    break;
                if (mode == "--benchmark")
                    s.resume();
                auto phaseStart = std::chrono::steady_clock::now();
                s.advance(1. / 50.);
                logDebugTimelineState();
                advanceNanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now() - phaseStart)
                                          .count();
                ++advancedFrames;
                if (s.movie) {
                    phaseStart = std::chrono::steady_clock::now();
                    s.renderFrame(s.resolution);
                    renderNanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - phaseStart)
                                             .count();
                }
            }
            if (mode == "--debug-frames" && argc >= 5) {
                const auto image = s.renderFrame(s.resolution);
                if (!image.save(QString::fromLocal8Bit(argv[4])))
                    fail("Failed to save debug frame render");
            }
            const auto elapsed = timer.elapsed();
            std::cout << (mode == "--debug-frames" ? "Debug frames: " : "Benchmark: ")
                      << (mode == "--debug-frames" ? advancedFrames : frames)
                      << " advanced of " << frames << " requested, tick " << s.tick << " in "
                      << elapsed << " ms"
                      << (advancedFrames ? " (" + std::to_string(elapsed / double(advancedFrames)) + " ms/frame)"
                                 : "")
                      << " state=" << initialDigest.toStdString() << "->"
                      << s.debugStateDigest().toStdString() << "\n";
            if (mode == "--benchmark")
                std::cout << "  simulation_ticks=" << s.metrics.simulationTicks
                          << " avm1_action_dispatches=" << s.metrics.avm1ActionDispatches
                          << " abc_opcode_dispatches=" << s.avm2InstructionDispatchCount()
                          << " advance_ms=" << advanceNanoseconds / 1.0e6
                          << " render_ms=" << renderNanoseconds / 1.0e6 << "\n";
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
    Window w(compileNative);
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
