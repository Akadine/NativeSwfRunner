#include "avm2.h"
#include "avm1_vm_ops.h"
#include "artifact.h"
#include "audio.h"
#include "asset_resolver.h"
#include "display.h"
#include "filter.h"
#include "library.h"
#include "logger.h"
#include "reader.h"
#include "avm_session.h"
#include "avm_session_helpers.h"
#include "timer.h"
#include "vm_instruction.h"
#include "worker_client.h"
#include "worker_viewport.h"
#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QTemporaryDir>
#include <QTimer>
#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <thread>
#include <tuple>
#include <utility>

static std::atomic_uint64_t runtimeAssertions{0};
static constexpr double frameSecondsAt30Fps = 1. / 30.;

class RuntimeProgress final {
public:
    RuntimeProgress()
        : started(std::chrono::steady_clock::now()), reporter([this] { report(); }) {}

    ~RuntimeProgress() {
        stopped.store(true, std::memory_order_relaxed);
        if (reporter.joinable())
            reporter.join();
        print(true);
    }

private:
    void report() {
        while (!stopped.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!stopped.load(std::memory_order_relaxed))
                print(false);
        }
    }

    void print(bool final) const {
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - started).count();
        const auto minutes = elapsed / 60;
        const auto seconds = elapsed % 60;
        std::cout << '\r' << (final ? "[runtime-tests done] " : "[runtime-tests] ")
                  << runtimeAssertions.load(std::memory_order_relaxed)
                  << " assertions passed · " << minutes << ':' << (seconds < 10 ? "0" : "")
                  << seconds << " elapsed" << (final ? '\n' : ' ') << std::flush;
    }

    std::chrono::steady_clock::time_point started;
    std::atomic_bool stopped{false};
    std::thread reporter;
};

static void check(bool v, const char *s) {
    runtimeAssertions.fetch_add(1, std::memory_order_relaxed);
    if (!v)
        throw std::runtime_error(s);
}
static QByteArray bytes(const QString &p) {
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly))
        throw std::runtime_error("Cannot open fixture: " + p.toStdString());
    return f.readAll();
}

// Single-frame, input-free imports use the same generated expectations as
// the independent worker runner. Check the full trace including blank lines.
static void checkImportedStartTrace(const QString &dir, const QString &name) {
    const auto root = dir + "/ruffle-import/";
    if (!QDir(root).exists())
        return; // An independent NSR checkout can build without RuffleTrace.
    const auto prefix = root + name + '/';
    const auto pin = QJsonDocument::fromJson(bytes(prefix + "trace.assertions.json")).object();
    const auto hash = QCryptographicHash::hash(bytes(prefix + "test.swf"),
                                                QCryptographicHash::Sha256).toHex();
    check(pin.value("source_swf_sha256").toString().toLatin1() == hash &&
              pin.value("iterations").toInt() > 0 && pin.value("expected_trace").isString(),
          "Stale or invalid imported fixture pin");
    QString trace;
    auto logger = nsr::Logger::global();
    logger.setMinimum(nsr::LogLevel::Info);
    logger.setSink([&trace](const nsr::LogRecord &record) {
        if (record.scope == "avm1.trace")
            trace += QString::fromStdString(record.message) + '\n';
    });
    nsr::AvmSession session;
    session.open(prefix + "test.swf");
    session.resume();
    for (int i = 0; i < pin.value("iterations").toInt(); ++i) {
        if (pin.value("iteration_mode").toString() == "frames")
            session.advanceFrames(1);
        else if (session.movie && session.movie->swf.fps > 0.)
            session.advance(1. / session.movie->swf.fps);
    }
    logger.setSink({});
    logger.setMinimum(nsr::LogLevel::Debug);
    const auto expected = pin.value("expected_trace").toString();
    const auto actual = trace.replace("\r\n", "\n");
    check(session.playable && (actual == expected ||
              (!expected.endsWith('\n') && actual == expected + '\n')),
          qPrintable(QString("Imported AVM1 trace mismatch for %1 (%2 vs %3 characters)")
                         .arg(name).arg(actual.size()).arg(expected.size()) +
                     QStringLiteral("\nactual:\n") + actual +
                     QStringLiteral("\nexpected:\n") + expected));
}
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    RuntimeProgress progress;
    // Keep pixel-exact fixture pins deterministic by disabling stage-quality
    // coverage for the suite. The live ToggleQuality test temporarily removes
    // this override; GUI post-render scaling AA is a separate setting.
    qputenv("NSR_DISABLE_ANTIALIASING", "1");
    try {
        if (argc != 2)
            return 2;
        check(!nsr::workerSimulationIsBehind(0.) &&
                  !nsr::workerSimulationIsBehind(nsr::workerRenderTickLagTolerance) &&
                  nsr::workerSimulationIsBehind(nsr::workerRenderTickLagTolerance + .001) &&
                  std::abs(nsr::workerCatchUpFrameStepSeconds(.25, 12., 1.) - 1. / 12.) <
                      1e-12 &&
                  nsr::workerCatchUpFrameStepSeconds(.03, 12., 1.) == .03 &&
                  std::abs(nsr::workerCatchUpFrameStepSeconds(.1, 12., 10.) - 1. / 120.) <
                      1e-12 &&
                  nsr::workerSimulationStepSeconds(.25, 12., 1.) == 1. / 12. &&
                  std::abs(nsr::workerSimulationStepSeconds(.25, 12., 10.) - 1. / 120.) <
                      1e-12 &&
                  nsr::workerSimulationStepSeconds(2., 1., .5) == 2. &&
                  nsr::workerCappedPendingTickSeconds(.04, .2, 20., 1.) == .05 &&
                  std::abs(nsr::workerCappedPendingTickSeconds(.01, .01, 20., 1.) - .02) <
                      1e-12 &&
                  nsr::workerCappedPendingTickSeconds(.04, .2, 20., 0.) == 0.,
              "Worker frame-sized simulation pacing is invalid");
        check(nsr::playbackTimerIntervalMs(120., 1.) == 8 &&
                  nsr::playbackTimerIntervalMs(30., 1.) == 33 &&
                  nsr::playbackTimerIntervalMs(30., 2.) == 16 &&
                  nsr::playbackTimerIntervalMs(0., 1.) == 16,
              "GUI timer interval must follow the SWF frame rate and speed");
        {
            nsr::QtDisplaySurface surface;
            QVector<QPair<QString, bool>> keyEvents;
            surface.setInputHandler([&](const QString &type, int, int, bool pressed, int) {
                keyEvents.push_back({type, pressed});
            });
            QKeyEvent zPress(QEvent::KeyPress, Qt::Key_Z, Qt::NoModifier,
                             QStringLiteral("z"));
            QKeyEvent zRelease(QEvent::KeyRelease, Qt::Key_Z, Qt::NoModifier,
                               QStringLiteral("z"));
            QKeyEvent shiftedZ(QEvent::KeyPress, Qt::Key_Z, Qt::ShiftModifier,
                               QStringLiteral("Z"));
            QCoreApplication::sendEvent(&surface, &zPress);
            QCoreApplication::sendEvent(&surface, &zRelease);
            QCoreApplication::sendEvent(&surface, &shiftedZ);
            const auto lower = keyEvents.size() > 0
                                   ? nsr::decodeHostKey(keyEvents[0].first.mid(4))
                                   : nsr::FlashKey{};
            const auto upper = keyEvents.size() > 3
                                   ? nsr::decodeHostKey(keyEvents[3].first.mid(4))
                                   : nsr::FlashKey{};
            check(keyEvents.size() == 5 && keyEvents[0].first == QStringLiteral("key:z") &&
                      keyEvents[0].second && keyEvents[1].first == QStringLiteral("text:z") &&
                      keyEvents[1].second && keyEvents[2].first == QStringLiteral("key:z") &&
                      !keyEvents[2].second && keyEvents[3].first == QStringLiteral("key:Z") &&
                      keyEvents[3].second && keyEvents[4].first == QStringLiteral("text:Z") &&
                      keyEvents[4].second && lower.buttonCode == 'z' &&
                      lower.legacyCode == 'Z' && upper.buttonCode == 'Z' &&
                      upper.legacyCode == 'Z',
                  "GUI key input must preserve typed text separately from case-sensitive keyPress");
        }
        {
            nsr::AvmSession editor;
            editor.open(QDir(argv[1]).absoluteFilePath("edit-text-demo.swf"));
            editor.resume();
            editor.movie->setEditableTextTarget(31);
            nsr::QtDisplaySurface surface;
            surface.setInputHandler([&](const QString &type, int x, int y, bool pressed,
                                        int modifiers) {
                editor.enqueueInput({type, double(x), double(y), pressed, modifiers,
                                     !type.startsWith(QStringLiteral("key:"))});
                editor.advance(0.);
            });
            QKeyEvent selectAll(QEvent::KeyPress, Qt::Key_A, Qt::ControlModifier,
                                QStringLiteral("a"));
            QKeyEvent letter(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier,
                             QStringLiteral("a"));
            QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier,
                            QStringLiteral("\r"));
            QCoreApplication::sendEvent(&surface, &selectAll);
            QCoreApplication::sendEvent(&surface, &letter);
            QCoreApplication::sendEvent(&surface, &enter);
            check(editor.movie->textContent.value(31).isEmpty() &&
                      editor.movie->takeEditableSubmission() == QStringLiteral("a"),
                  "Physical text followed by Enter must submit the typed value before clearing it");
        }
        {
            nsr::AvmSession keyboard;
            keyboard.open(QDir(argv[1]).absoluteFilePath(
                "avm1-keypress-toggle-gui-release-swf4-demo.swf"));
            keyboard.resume();
            nsr::QtDisplaySurface surface;
            surface.setInputHandler([&](const QString &type, int x, int y, bool pressed,
                                        int modifiers) {
                keyboard.enqueueInput({type, double(x), double(y), pressed, modifiers,
                                       !type.startsWith(QStringLiteral("key:"))});
                keyboard.advance(0.);
            });
            QKeyEvent spaceDown(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier,
                                QStringLiteral(" "));
            QCoreApplication::sendEvent(&surface, &spaceDown);
            const auto firstSpaceAction = keyboard.avm1GlobalProperty("toggleCount");
            check(std::get_if<double>(&firstSpaceAction) &&
                      std::get<double>(firstSpaceAction) == 1.,
                  "A physical Space press did not reach its SWF keyPress handler");
            QKeyEvent spaceRepeat(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier,
                                  QStringLiteral(" "), true);
            QKeyEvent repeatRelease(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier,
                                    QStringLiteral(" "), true);
            QCoreApplication::sendEvent(&surface, &repeatRelease);
            QCoreApplication::sendEvent(&surface, &spaceRepeat);
            QCoreApplication::sendEvent(&surface, &repeatRelease);
            QKeyEvent spaceUp(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier,
                              QStringLiteral(" "));
            QCoreApplication::sendEvent(&surface, &spaceUp);
            const auto repeatedSpaceAction = keyboard.avm1GlobalProperty("toggleCount");
            check(std::get_if<double>(&repeatedSpaceAction) &&
                      std::get<double>(repeatedSpaceAction) == 2.,
                  "OS Space auto-repeat was not forwarded as another SWF keyPress event");
        }
        check(nsr::workerNextDispatch(false, false, 0., 26., 1., false, false) ==
                  nsr::WorkerDispatch::None &&
                  nsr::workerNextDispatch(false, false, .25, 26., 1., false, false) ==
                      nsr::WorkerDispatch::Tick &&
                  nsr::workerNextDispatch(false, true, 0., 26., 1., false, false) ==
                      nsr::WorkerDispatch::Render &&
                  nsr::workerNextDispatch(false, true, .25, 26., 1., false, false) ==
                      nsr::WorkerDispatch::Tick &&
                  nsr::workerNextDispatch(true, false, .25, 26., 1., false, false) ==
                      nsr::WorkerDispatch::Render &&
                  nsr::workerNextDispatch(true, true, .25, 26., 1., true, false) ==
                      nsr::WorkerDispatch::None &&
                  nsr::workerNextDispatch(true, true, .25, 26., 1., false, true) ==
                      nsr::WorkerDispatch::None,
              "Worker render owed by a completed tick must precede backlogged simulation");
        {
            nsr::WorkerClient worker;
            QEventLoop loop;
            QTimer timeout;
            timeout.setSingleShot(true);
            QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
            int deliveredFrames = 0;
            const auto workerExecutable =
                QDir(QCoreApplication::applicationDirPath()).filePath("native-swf-runner");
            const auto cadenceFixture =
                QDir(argv[1]).absoluteFilePath("avm1-worker-playback-cadence-demo.swf");
            worker.start(
                workerExecutable, cadenceFixture,
                [&](const QImage &frame, uint64_t, uint16_t) {
                    if (frame.isNull())
                        return;
                    ++deliveredFrames;
                    if (deliveredFrames == 1) {
                        worker.advance(frameSecondsAt30Fps, 1., 30.);
                        worker.dispatchIfIdle();
                    } else {
                        loop.quit();
                    }
                },
                [](const QString &) {});
            timeout.start(3000);
            loop.exec();
            timeout.stop();
            worker.stop();
            check(deliveredFrames >= 2,
                  "Worker did not render immediately after its completed simulation tick");
        }
        {
            nsr::WorkerClient worker;
            QEventLoop loop;
            QTimer timeout;
            timeout.setSingleShot(true);
            QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
            bool initialFrameSeen = false;
            bool playbackPaused = true;
            bool blockedDispatch = false;
            bool advancedWhilePaused = false;
            bool resumedFrameSeen = false;
            quint64 initialTick = 0;
            quint64 resumedTick = 0;
            const auto workerExecutable =
                QDir(QCoreApplication::applicationDirPath()).filePath("native-swf-runner");
            const auto cadenceFixture =
                QDir(argv[1]).absoluteFilePath("avm1-worker-playback-cadence-demo.swf");
            worker.start(
                workerExecutable, cadenceFixture,
                [&](const QImage &frame, uint64_t tick, uint16_t) {
                    if (frame.isNull())
                        return;
                    if (!initialFrameSeen) {
                        initialFrameSeen = true;
                        initialTick = tick;
                        worker.advance(1. / 30., 1., 30.);
                        worker.requestRender();
                        worker.setPlaybackEnabled(false);
                        worker.advance(1. / 30., 1., 30.);
                        worker.requestRender();
                        blockedDispatch = !worker.dispatchIfIdle();
                        QTimer::singleShot(50, &loop, [&] {
                            playbackPaused = false;
                            worker.setPlaybackEnabled(true);
                            worker.advance(1. / 30., 1., 30.);
                            worker.dispatchIfIdle();
                        });
                    } else if (!playbackPaused) {
                        resumedFrameSeen = true;
                        loop.quit();
                    }
                },
                [&](const QString &status) {
                    if (!status.startsWith("advanced:"))
                        return;
                    const auto fields = status.split(':');
                    if (fields.size() < 3)
                        return;
                    bool ok = false;
                    const auto tick = fields[1].toULongLong(&ok);
                    if (!ok)
                        return;
                    if (playbackPaused)
                        advancedWhilePaused = true;
                    else
                        resumedTick = tick;
                });
            timeout.start(3000);
            loop.exec();
            timeout.stop();
            worker.stop();
            check(initialFrameSeen && blockedDispatch && !advancedWhilePaused &&
                      resumedFrameSeen && resumedTick > initialTick,
                  "Paused GUI state dispatched worker frames or failed to resume playback");
        }
        {
            nsr::WorkerClient worker;
            QEventLoop loop;
            QTimer timeout;
            timeout.setSingleShot(true);
            QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
            int deliveredFrames = 0;
            int advancedReplies = 0;
            quint64 initialTick = 0;
            quint64 steppedTick = 0;
            bool rejectedWhileRunning = false;
            bool stepAccepted = false;
            bool extraFrameWhilePaused = false;
            const auto workerExecutable =
                QDir(QCoreApplication::applicationDirPath()).filePath("native-swf-runner");
            const auto cadenceFixture =
                QDir(argv[1]).absoluteFilePath("avm1-worker-playback-cadence-demo.swf");
            worker.start(
                workerExecutable, cadenceFixture,
                [&](const QImage &frame, uint64_t tick, uint16_t) {
                    if (frame.isNull())
                        return;
                    ++deliveredFrames;
                    if (deliveredFrames == 1) {
                        initialTick = tick;
                        rejectedWhileRunning = !worker.stepFrame();
                        worker.setPlaybackEnabled(false);
                        stepAccepted = worker.stepFrame();
                    } else if (deliveredFrames == 2) {
                        steppedTick = tick;
                        QTimer::singleShot(100, &loop, &QEventLoop::quit);
                    } else {
                        extraFrameWhilePaused = true;
                        loop.quit();
                    }
                },
                [&](const QString &status) {
                    if (status.startsWith("advanced:"))
                        ++advancedReplies;
                });
            timeout.start(3000);
            loop.exec();
            timeout.stop();
            worker.stop();
            check(deliveredFrames == 2 && advancedReplies == 1 && rejectedWhileRunning &&
                      stepAccepted &&
                      steppedTick == initialTick + 1 && !extraFrameWhilePaused,
                  "Paused single-frame step did not advance and render exactly one movie frame");
        }
        {
            QTemporaryDir checkpointDirectory;
            nsr::AvmSession checkpointSession;
            const auto cadenceFixture =
                QDir(argv[1]).absoluteFilePath("avm1-worker-playback-cadence-demo.swf");
            checkpointSession.open(cadenceFixture);
            checkpointSession.pause(nsr::PauseReason::Game);
            checkpointSession.tick = 49;
            checkpointSession.simulationFrameSequence = 50;
            const auto checkpointPath = checkpointDirectory.filePath("checkpoint.sav");
            checkpointSession.save(checkpointPath);

            nsr::WorkerClient worker;
            QEventLoop loop;
            QTimer timeout;
            timeout.setSingleShot(true);
            QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
            bool commandsSent = false;
            bool stateSaved = false;
            bool continuedAfterSave = false;
            QJsonObject acceptedInput;
            const auto stateDirectory = checkpointDirectory.filePath("nsr-slots");
            const auto inputRecordPath = checkpointDirectory.filePath("input.jsonl");
            const auto workerExecutable =
                QDir(QCoreApplication::applicationDirPath()).filePath("native-swf-runner");
            worker.start(
                workerExecutable, cadenceFixture,
                [&](const QImage &frame, uint64_t, uint16_t) {
                    if (frame.isNull())
                        return;
                    if (stateSaved) {
                        continuedAfterSave = true;
                        loop.quit();
                        return;
                    }
                    if (commandsSent)
                        return;
                    commandsSent = true;
                    worker.send({{"command", "input"}, {"event", "mouse"},
                                 {"x", 210.}, {"y", 345.}, {"pressed", true},
                                 {"modifiers", 0}, {"textinput", false}});
                    worker.send({{"command", "stateSlot"}, {"slot", 3}});
                    worker.send({{"command", "saveState"}});
                },
                [&](const QString &status) {
                    if (status.startsWith(QStringLiteral("state-saved:"))) {
                        stateSaved = true;
                        worker.send({{"command", "tick"}, {"seconds", 0.1}});
                    } else if (status.startsWith(QStringLiteral("advanced:")) && stateSaved) {
                        const auto fields = status.split(':');
                        continuedAfterSave = fields.size() >= 4 &&
                            fields[2] == QStringLiteral("0") &&
                            fields[3].toULongLong() > 50;
                        loop.quit();
                    }
                },
                {}, true, 1., std::optional<QString>{checkpointPath},
                std::optional<QString>{stateDirectory}, std::optional<QString>{inputRecordPath},
                [&](const QJsonObject &input) { acceptedInput = input; });
            timeout.start(3000);
            loop.exec();
            timeout.stop();
            worker.stop();

            const auto slotPath = stateDirectory + "/" +
                                  QFileInfo(cadenceFixture).fileName() + ".3.sav";
            const auto savedCheckpoint = QFileInfo::exists(slotPath)
                                             ? QJsonDocument::fromJson(bytes(slotPath)).object()
                                             : QJsonObject{};
            const auto recordedInput = QFileInfo::exists(inputRecordPath)
                                           ? QJsonDocument::fromJson(bytes(inputRecordPath)).object()
                                           : QJsonObject{};
            const bool workerCheckpointPass =
                  stateSaved && continuedAfterSave && commandsSent &&
                      acceptedInput.value("event").toString() == "mouse" &&
                      acceptedInput.value("frame").toString() == "50" &&
                      recordedInput.value("frame").toDouble() == 50. &&
                      recordedInput.value("x").toDouble() == 210. &&
                      recordedInput.value("y").toDouble() == 345. &&
                      recordedInput.value("textinput").toBool() == false &&
                      savedCheckpoint.value("frame").toString() == "50" &&
                      savedCheckpoint.value("simulationFrameSequence").toString() == "50";
            if (!workerCheckpointPass) {
                const auto detail = QStringLiteral(
                    "Worker checkpoint failed: saved=%1 sent=%2 accepted=%3 record=%4 state=%5")
                    .arg(stateSaved)
                    .arg(commandsSent)
                    .arg(QString::fromUtf8(QJsonDocument(acceptedInput).toJson(QJsonDocument::Compact)))
                    .arg(QString::fromUtf8(QJsonDocument(recordedInput).toJson(QJsonDocument::Compact)))
                    .arg(QString::fromUtf8(QJsonDocument(savedCheckpoint).toJson(QJsonDocument::Compact)));
                check(false, detail.toUtf8().constData());
            } else {
                check(true, "Worker stateFile, input recording, stateSlot, saveState, and resume passed");
            }
        }
        {
            QImage source(2, 1, QImage::Format_ARGB32);
            source.setPixel(0, 0, 0xffff0000);
            source.setPixel(1, 0, 0xff00ff00);
            const auto raw = nsr::workerEncodeRawFrame(source);
            nsr::WorkerFrameFormat format;
            check(raw.width == 2 && raw.height == 1 && raw.bytes.size() == 8 &&
                      nsr::workerRawFrameByteCount(2, 1) == 8 &&
                      nsr::workerRawFrameByteCount(0, 1) == 0 &&
                      nsr::workerFrameFormatFromName(
                          QLatin1String(nsr::workerRawFrameFormat), format) &&
                      format == nsr::WorkerFrameFormat::RawRgba8888,
                  "Worker raw frame encoding is invalid");
            const auto decoded = nsr::workerDecodeFrame(raw.bytes, format, raw.width, raw.height);
            check(!decoded.isNull() && decoded.size() == source.size() &&
                      decoded.pixel(0, 0) == source.pixel(0, 0) &&
                      decoded.pixel(1, 0) == source.pixel(1, 0) &&
                      nsr::workerDecodeFrame(raw.bytes, nsr::WorkerFrameFormat::Png,
                                             raw.width, raw.height)
                          .isNull(),
                  "Worker raw frame decoding is invalid");
        }
        check(nsr::workerScaleFactorFromValue(QStringLiteral("2.25")) == 2.25 &&
                  nsr::workerScaleFactorFromValue(QStringLiteral("invalid")) == 2.25 &&
                  nsr::workerViewportForScale({500, 350}, 2.25) == QSize(1125, 788) &&
                  nsr::workerInputPointForScale(QPointF(455, 7), 2.25) ==
                      QPointF(1023.75, 15.75),
              "Worker physical-scale viewport dimensions or input mapping are invalid");
        check(nsr::displayTargetRect({400, 300}, {800, 600},
                                     nsr::DisplayScaleMode::Unscaled) ==
                      QRectF(200, 150, 400, 300) &&
                  nsr::displayTargetRect({400, 300}, {1000, 600},
                                         nsr::DisplayScaleMode::ZoomToFit) ==
                      QRectF(100, 0, 800, 600) &&
                  nsr::displayTargetRect({400, 300}, {1000, 600},
                                         nsr::DisplayScaleMode::StretchToFit) ==
                      QRectF(0, 0, 1000, 600) &&
                  nsr::displayTargetRect({400, 300}, {1000, 600},
                                         nsr::DisplayScaleMode::CropToFit) ==
                      QRectF(0, -75, 1000, 750),
              "Native-size display scaling modes produced incorrect target rectangles");
        {
            nsr::QtDisplaySurface surface;
            surface.resize(600, 600);
            surface.present(QImage(400, 200, QImage::Format_ARGB32_Premultiplied));
            bool centeredInput = true;
            for (const auto mode : {nsr::DisplayScaleMode::Unscaled,
                                    nsr::DisplayScaleMode::ZoomToFit,
                                    nsr::DisplayScaleMode::StretchToFit,
                                    nsr::DisplayScaleMode::CropToFit}) {
                surface.setScaleMode(mode);
                centeredInput = centeredInput &&
                                surface.framePoint(QPoint(300, 300)) == QPoint(200, 100);
            }
            surface.setInteractivePointer(true);
            const bool handCursor = surface.cursor().shape() == Qt::PointingHandCursor;
            surface.setInteractivePointer(false);
            const bool arrowCursor = surface.cursor().shape() == Qt::ArrowCursor;
            check(centeredInput && handCursor && arrowCursor,
                  "Pointer mapping or interactive hand-cursor feedback is incorrect");
        }
        {
            using Mode = nsr::StageQuality::Mode;
            const std::array choices{
                std::tuple{Mode::Low, QStringLiteral("low"), QStringLiteral("LOW"), 1, false},
                std::tuple{Mode::Medium, QStringLiteral("medium"), QStringLiteral("MEDIUM"), 2, false},
                std::tuple{Mode::High, QStringLiteral("high"), QStringLiteral("HIGH"), 4, false},
                std::tuple{Mode::Best, QStringLiteral("best"), QStringLiteral("BEST"), 4, false},
                std::tuple{Mode::High8x8, QStringLiteral("8x8"), QStringLiteral("8X8"), 8, false},
                std::tuple{Mode::High8x8Linear, QStringLiteral("8x8linear"), QStringLiteral("8X8"), 8, true},
                std::tuple{Mode::High16x16, QStringLiteral("16x16"), QStringLiteral("16X16"), 16, false},
                std::tuple{Mode::High16x16Linear, QStringLiteral("16x16linear"), QStringLiteral("16X16"), 16, true},
            };
            nsr::StageQuality stageQuality;
            bool allMapped = true;
            for (const auto &[mode, token, avmName, samples, linear] : choices) {
                stageQuality.set(mode);
                allMapped = allMapped && nsr::StageQuality::parse(token) == mode &&
                            stageQuality.token() == token && stageQuality.name() == avmName &&
                            stageQuality.samples() == samples &&
                            stageQuality.linear() == linear;
            }
            stageQuality.set(Mode::High16x16Linear);
            stageQuality.toggle();
            const bool toggledLow = stageQuality.mode == Mode::Low;
            stageQuality.toggle();
            check(allMapped && toggledLow &&
                      stageQuality.mode == Mode::High16x16Linear,
                  "The eight AVM StageQuality choices or ToggleQuality restore mode were lost");
        }
        {
            nsr::QtDisplaySurface surface;
            QStringList keyboardEvents;
            surface.setInputHandler([&keyboardEvents](const QString &type, int, int,
                                                       bool pressed, int) {
                keyboardEvents.push_back(type + (pressed ? QStringLiteral(":down")
                                                         : QStringLiteral(":up")));
            });
            QKeyEvent spaceDown(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier,
                                QStringLiteral(" "));
            QCoreApplication::sendEvent(&surface, &spaceDown);
            QKeyEvent spaceRepeat(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier,
                                  QStringLiteral(" "), true);
            QCoreApplication::sendEvent(&surface, &spaceRepeat);
            QKeyEvent repeatRelease(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier,
                                    QStringLiteral(" "), true);
            QCoreApplication::sendEvent(&surface, &repeatRelease);
            QKeyEvent spaceUp(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier,
                              QStringLiteral(" "));
            QCoreApplication::sendEvent(&surface, &spaceUp);
            check(keyboardEvents == QStringList{
                      QStringLiteral("key:SPACE:down"), QStringLiteral("text: :down"),
                      QStringLiteral("key:SPACE:down"), QStringLiteral("text: :down"),
                      QStringLiteral("key:SPACE:up"), QStringLiteral("key:SPACE:up")},
                  "The GUI did not map Space or forward auto-repeat key and text events");
        }
        {
            auto parent = std::make_shared<nsr::AvmObject>();
            auto farther = std::make_shared<nsr::AvmObject>();
            auto nearer = std::make_shared<nsr::AvmObject>();
            farther->set("name", QStringLiteral("twin"));
            farther->set("depth", 5.);
            farther->set("__timelinePlaced", true);
            nearer->set("name", QStringLiteral("twin"));
            nearer->set("depth", 1.);
            nearer->set("__timelinePlaced", true);
            parent->addChild(farther);
            parent->addChild(nearer);
            check(parent->targetChildByName(QStringLiteral("twin")) == nearer &&
                      parent->targetChildByName(QStringLiteral("twin")) == nearer,
                  "Cached AVM1 target lookup did not retain the lowest-depth duplicate");
            nearer->set("name", QStringLiteral("renamed"));
            check(parent->targetChildByName(QStringLiteral("twin")) == farther &&
                      parent->targetChildByName(QStringLiteral("renamed")) == nearer,
                  "Cached AVM1 target lookup did not invalidate after a child rename");
            nearer->set("name", QStringLiteral("twin"));
            farther->set("depth", 0.);
            check(parent->targetChildByName(QStringLiteral("twin")) == farther,
                  "Cached AVM1 target lookup did not invalidate after a depth change");
            farther->set("__timelinePlaced", false);
            check(parent->targetChildByName(QStringLiteral("twin")) == nearer,
                  "Cached AVM1 target lookup retained a no-longer-placed child");
            farther->set("__timelinePlaced", true);
            auto newChild = std::make_shared<nsr::AvmObject>();
            newChild->set("name", QStringLiteral("twin"));
            newChild->set("depth", -1.);
            newChild->set("__timelinePlaced", true);
            parent->addChild(newChild);
            check(parent->targetChildByName(QStringLiteral("twin")) == newChild &&
                      parent->targetChildByName(QStringLiteral("TWIN"), true) == newChild,
                  "Cached AVM1 target lookup did not invalidate after insertion or fold legacy case");
            parent->removeChild(newChild);
            check(parent->targetChildByName(QStringLiteral("twin")) == farther,
                  "Cached AVM1 target lookup did not invalidate after removal");
        }
        {
            const auto registration = nsr::Abc::parse(
                bytes(QString::fromLocal8Bit(argv[1]) + "/frame-script-registration.abc"),
                "frame-script-registration");
            nsr::Avm2Interpreter runtime(registration);
            auto clip = std::make_shared<nsr::AvmObject>();
            int calls = 0;
            nsr::AvmFunction callback = [&calls](const std::vector<double> &) {
                return double(++calls);
            };
            for (const auto frame : {0., 1., 3.})
                runtime.run(registration.bodies.front(), {frame, callback}, clip);
            check(calls == 0, "addFrameScript executed callbacks during registration");
            check(runtime.executeTimelineFrame(clip, 0) && calls == 1 &&
                      runtime.executeTimelineFrame(clip, 0) && calls == 1 &&
                      runtime.executeTimelineFrame(clip, 1) && calls == 2 &&
                      runtime.executeTimelineFrame(clip, 2) && calls == 2 &&
                      runtime.executeTimelineFrame(clip, 3) && calls == 3,
                  "Frame callbacks did not follow distinct frame entries");
            runtime.executeTimelineFrame(clip, 0);
            check(calls == 4, "Reentering a scripted frame did not run its callback");
            runtime.run(registration.bodies.front(), {3., nsr::AvmValue{}}, clip);
            runtime.executeTimelineFrame(clip, 3);
            check(calls == 4, "Non-callable addFrameScript did not remove the callback");
            check(runtime.bootstrapDocumentClass("MovieClip"),
                  "Timeline navigation fixture did not construct its document root");
            const auto root = std::get<nsr::AvmObjectPtr>(runtime.globalProperty("root"));
            const auto nestedClip = runtime.instantiateClass("MovieClip");
            root->addChild(nestedClip);
            nsr::avmCall(nestedClip->get("gotoAndStop"), {3.});
            check(!runtime.takeFrameRequest() &&
                      nsr::avmNumber(nestedClip->get("currentFrame")) == 3. &&
                      !nsr::avmTruthy(nestedClip->get("playing")),
                  "Nested MovieClip navigation rewound the document timeline");
            nsr::avmCall(root->get("gotoAndPlay"), {2.});
            check(runtime.takeFrameRequest() == std::optional<uint64_t>(1),
                  "Document MovieClip navigation did not request its frame");
        }
        {
            nsr::Reader malformed(QByteArray::fromHex("ffffffff7f"));
            bool rejected = false;
            try {
                malformed.var();
            } catch (const std::exception &error) {
                rejected = QString::fromUtf8(error.what()).contains("Oversized variable integer") &&
                           QString::fromUtf8(error.what()).contains("byte 4");
            }
            check(rejected && malformed.pos == 5,
                  "Oversized variable integer was not bounded and classified");
        }
        {
            nsr::Reader operand(QByteArray::fromHex("ffac02ee"), 1);
            check(operand.var() == 300 && operand.pos == 2 && operand.remaining() == 1 &&
                      operand.u8() == 0xee && operand.remaining() == 0,
                  "Offset binary reader did not retain slice-relative positions");
            nsr::Reader text(QByteArray::fromHex("78616263007a"), 1);
            check(text.cstring() == "abc" && text.pos == 4 && text.remaining() == 1 &&
                      text.u8() == 'z',
                  "Offset binary reader did not bound NUL strings to its backing data");
        }
        {
            const QByteArray methodCode = QByteArray::fromHex("ffac02ee");
            nsr::VarintReader operand(methodCode, 1);
            const bool offsetValid = operand.var() == 300 && operand.pos == 2;
            bool truncatedRejected = false;
            const QByteArray truncatedCode = QByteArray::fromHex("80");
            nsr::VarintReader truncated(truncatedCode);
            try {
                truncated.var();
            } catch (const std::exception &error) {
                truncatedRejected = QString::fromUtf8(error.what()).contains(
                    "Truncated binary data at byte 1");
            }
            bool oversizedRejected = false;
            const QByteArray oversizedCode = QByteArray::fromHex("ffffffff7f");
            nsr::VarintReader oversized(oversizedCode);
            try {
                oversized.var();
            } catch (const std::exception &error) {
                oversizedRejected = QString::fromUtf8(error.what()).contains(
                                        "Oversized variable integer at byte 4") &&
                                    oversized.pos == 5;
            }
            const QByteArray wideCode = QByteArray::fromHex("ffffffff0f");
            nsr::VarintReader wide(wideCode);
            check(offsetValid && truncatedRejected && oversizedRejected &&
                      wide.var(32) == 0xffffffffu && wide.pos == 5,
                  "Non-owning ABC varint reader changed offsets or bounded integer handling");
        }
        {
            const auto candidates = nsr::AssetResolver::plan(
                "https://game.example/assets/config.json", "/tmp/movie");
            check(candidates.size() == 3 && candidates[0].source == "original" &&
                      candidates[1].source == "internet-archive-availability" &&
                      candidates[2].source == "wayback-replay" &&
                      nsr::AssetResolver::diagnostic("https://game.example/assets/config.json",
                                                     candidates)
                          .contains("attempted original="),
                  "Preservation archive asset candidate planning failed");
            const auto local = nsr::AssetResolver::plan("data/config.json", "/tmp/movie");
            check(local.size() == 1 && !local.front().remote &&
                      local.front().location == "/tmp/movie/data/config.json",
                  "Local asset candidate planning failed");
            nsr::AssetResolveOptions rootOptions;
            rootOptions.enforceAssetRoot = true;
            const auto escaped = nsr::AssetResolver::resolve("/etc/passwd", "/tmp/movie",
                                                              rootOptions);
            check(!escaped.ok && escaped.error.contains("resource escapes asset root"),
                  "Asset resolver allowed a path outside the SWF root");
            const auto disabled = nsr::AssetResolver::resolve(
                "https://game.example/assets/config.json", "/tmp/movie");
            check(!disabled.ok && disabled.error == "network fallback disabled" &&
                      disabled.attempts.size() == 3,
                  "Network fallback was not disabled deterministically");
            nsr::AssetResolveOptions options;
            options.allowNetwork = true;
            options.maxRedirects = 2;
            options.useCache = true;
            options.cacheDirectory = "/tmp/nsr-test-cache";
            bool sawBounds = false;
            const auto injected = nsr::AssetResolver::resolve(
                "https://game.example/assets/config.json", "/tmp/movie", options,
                [&sawBounds](const nsr::AssetCandidate &candidate, const nsr::AssetResolveOptions &seen,
                   QString &error) {
                    sawBounds = seen.maxRedirects == 2 && seen.useCache &&
                                seen.cacheDirectory == "/tmp/nsr-test-cache";
                    if (candidate.source == "wayback-replay")
                        return QByteArray("archived-config");
                    error = "not found";
                    return QByteArray();
                });
            check(injected.ok && sawBounds && injected.source == "wayback-replay" &&
                      injected.data == QByteArray("archived-config") && injected.attempts.size() == 3,
                  "Injected archive resolver fallback failed");
        }
        {
            nsr::Sound pcm;
            pcm.rate = 11025.;
            pcm.bits = 8;
            pcm.channels = 1;
            pcm.data = QByteArray::fromHex("0080ff");
            const auto wav = nsr::makePcmWave(pcm);
            check(wav.startsWith("RIFF") && wav.mid(8, 4) == "WAVE" &&
                      wav.mid(12, 4) == "fmt " && wav.mid(36, 4) == "data" &&
                      uint8_t(wav.at(44)) == 0 && uint8_t(wav.at(46)) == 0xff,
                  "PCM backend WAV conversion failed");
            pcm.bits = 24;
            check(nsr::makePcmWave(pcm).isEmpty(), "Invalid PCM metadata was accepted");
            check(nsr::isPlayableSoundFormat("MP3") && nsr::isPlayableSoundFormat("PCM LE") &&
                      nsr::isPlayableSoundFormat("ADPCM") &&
                      nsr::isPlayableSoundFormat("WAV") && nsr::isPlayableSoundFormat("FLAC") &&
                      nsr::isPlayableSoundFormat("MIDI") &&
                      nsr::isPlayableSoundFormat("Nellymoser 16k") &&
                      nsr::isPlayableSoundFormat("Nellymoser 8k") &&
                      nsr::isPlayableSoundFormat("Speex") &&
                      !nsr::isPlayableSoundFormat("codec 1"),
                  "Sound codec classification failed");
            nsr::Sound container;
            container.format = "FLAC";
            container.data = QByteArray("fLaC\0demo");
            check(nsr::audioPayload(container) == container.data,
                  "FLAC container payload was rewritten");
            container.format = "WAV";
            container.data = QByteArray("RIFFdemo");
            check(nsr::audioPayload(container) == container.data,
                  "WAV container payload was rewritten");
            container.format = "Speex";
            container.data = QByteArray("speex-payload");
            check(nsr::audioPayload(container) == container.data,
                  "Backend-dependent Speex payload was not preserved");
            nsr::Sound adpcm;
            adpcm.format = "ADPCM";
            adpcm.rate = 8000.;
            adpcm.bits = 16;
            adpcm.channels = 1;
            adpcm.samples = 2;
            // 2-bit SWF ADPCM: code width, zero predictor, zero step index,
            // and two zero deltas. The predictor initializes decoder state;
            // each emitted sample comes from a code, as in Ruffle's decoder.
            adpcm.data = QByteArray::fromHex("00000000");
            const auto decodedAdpcm = nsr::decodeSwfAdpcm(adpcm);
            if (!(decodedAdpcm.size() == 4 && decodedAdpcm == QByteArray::fromHex("03000600") &&
                  nsr::audioPayload(adpcm).startsWith("RIFF")))
                throw std::runtime_error("SWF ADPCM decoding failed: bytes=" +
                                         std::to_string(decodedAdpcm.size()) +
                                         " payload=" +
                                         std::to_string(nsr::audioPayload(adpcm).size()) +
                                         " hex=" + decodedAdpcm.toHex().toStdString());
            {
                QByteArray blockData;
                int bitPosition = 0;
                const auto writeBits = [&](uint32_t value, int count) {
                    // SWF bit fields are written big-endian bit order: the first
                    // bit of a field lands in the high bit of its byte.
                    for (int bit = count - 1; bit >= 0; --bit, ++bitPosition) {
                        const auto byteIndex = bitPosition / 8;
                        if (byteIndex >= blockData.size())
                            blockData.append(char(0));
                        if ((value >> bit) & 1u)
                            blockData[byteIndex] = char(uint8_t(blockData[byteIndex]) |
                                                        (1u << (7 - bitPosition % 8)));
                    }
                };
                // Ruffle's three-bit ADPCM index table is [-1, -1, 2, 4].
                // Repeated magnitude-2 codes from step index zero should
                // therefore grow the predictor by 8, 11, 13, then 16.
                writeBits(1, 2); // 3-bit code width
                writeBits(0, 16); // initial predictor
                writeBits(0, 6); // initial step index
                for (int i = 0; i < 4; ++i)
                    writeBits(2, 3);
                adpcm.samples = 4;
                adpcm.data = blockData;
                check(nsr::decodeSwfAdpcm(adpcm) == QByteArray::fromHex("0800130020003000"),
                      "Three-bit SWF ADPCM step-index updates diverged from Ruffle");

                blockData.clear();
                bitPosition = 0;
                writeBits(0, 2); // 2-bit code width
                writeBits(0, 16); // first block predictor
                writeBits(0, 6); // first block step index
                for (int i = 0; i < 4095; ++i)
                    writeBits(0, 2);
                writeBits(1000, 16); // second block predictor initializes sample 4095
                writeBits(0, 6);
                writeBits(0, 2);
                adpcm.samples = 4097;
                adpcm.data = blockData;
                const auto restartedAdpcm = nsr::decodeSwfAdpcm(adpcm);
                check(restartedAdpcm.size() == 4097 * 2 &&
                          uint8_t(restartedAdpcm[4095 * 2]) == 0xeb &&
                          uint8_t(restartedAdpcm[4095 * 2 + 1]) == 0x03,
                      "SWF ADPCM predictor was not reset at the 4095-frame block boundary");
            }
            adpcm.data = QByteArray::fromHex("00");
            adpcm.samples = 2;
            check(nsr::decodeSwfAdpcm(adpcm).isEmpty() && nsr::audioPayload(adpcm).isEmpty(),
                  "Malformed SWF ADPCM was accepted");
        }
        {
            QImage source(8, 8, QImage::Format_ARGB32_Premultiplied);
            source.fill(Qt::transparent);
            source.setPixelColor(4, 4, QColor(255, 255, 255, 255));
            check(!nsr::renderBlurFilter(source, 3).isNull(), "Blur filter rendering failed");
            check(!nsr::renderGlowFilter(source, QColor(255, 0, 0, 180), 3).isNull(),
                  "Glow filter rendering failed");
            check(!nsr::renderDropShadowFilter(source, QColor(0, 0, 0, 180), 1, 2).isNull(),
                  "Drop shadow filter rendering failed");
        }
        {
            const auto parsed = nsr::avmJsonParse(R"({"name":"demo","items":[1,true,null]})");
            check(std::holds_alternative<nsr::AvmObjectPtr>(parsed), "JSON object parse failed");
            const auto object = std::get<nsr::AvmObjectPtr>(parsed);
            check(object && nsr::avmString(object->get("name")) == "demo",
                  "JSON object properties failed");
            const auto items = std::get<nsr::AvmObjectPtr>(object->get("items"));
            check(items && nsr::avmNumber(items->get("length")) == 3. &&
                      nsr::avmTruthy(items->get("1")),
                  "JSON array conversion failed");
            check(nsr::avmJsonStringify(parsed).contains("\"name\":\"demo\""),
                  "JSON stringify failed");
            check(std::holds_alternative<std::monostate>(nsr::avmJsonParse("{bad")),
                  "Malformed JSON was accepted");
        }
        {
            auto target = std::make_shared<nsr::AvmObject>();
            bool sawEvent = false;
            target->addEventListener("click", nsr::AvmEventFunction([&](const nsr::AvmObjectPtr &event) {
                sawEvent = event && nsr::avmString(event->get("type")) == "click" &&
                           std::get<nsr::AvmObjectPtr>(event->get("target")) == target;
                event->set("propagationStopped", true);
                event->set("defaultPrevented", true);
                return 0.;
            }));
            check(target->dispatchEvent("click") == 1 && sawEvent,
                  "Event object listener dispatch failed");
        }
        QString dir = QString::fromLocal8Bit(argv[1]);
        {
            const auto swfInfo = nsr::AssetResolver::inspectSwfPayload(bytes(dir + "/square-C.swf"));
            check(swfInfo.isSwf && swfInfo.valid && swfInfo.version == 6 && swfInfo.frames == 1 &&
                      !swfInfo.sourceHash.isEmpty(),
                  "Fetched SWF payload inspection failed");
            const auto nested = nsr::Movie::loadBytes(bytes(dir + "/square-C.swf"),
                                                      "https://archive.example/square-C.swf");
            check(nested->complete && nested->path.startsWith("https://archive.example/") &&
                      nested->hash == swfInfo.sourceHash && !nested->render(0, {64, 64}).isNull(),
                  "Byte-backed nested Movie handoff failed");
            // The reference keeps a truncated zlib payload as a degraded
            // movie (tag_utils.rs:74-88 keeps the decoded prefix), so
            // inspection reports the usable prefix instead of a rejection.
            const auto badSwf = nsr::AssetResolver::inspectSwfPayload(bytes(dir + "/truncated.swf"));
            check(badSwf.isSwf && badSwf.valid,
                  "Malformed fetched SWF payload was rejected instead of degraded like the reference");
        }
        QTemporaryDir libraryRoot;
        check(libraryRoot.isValid(), "Temporary SWF library unavailable");
        QDir(libraryRoot.path()).mkpath("SWFs/nested");
        for (const auto &path : {libraryRoot.path() + "/SWFs/zeta.swf",
                                 libraryRoot.path() + "/SWFs/nested/Alpha.SWF"}) {
            QFile file(path);
            check(file.open(QIODevice::WriteOnly), "Cannot create library fixture");
        }
        nsr::SwfLibrary library(libraryRoot.path(), libraryRoot.path() + "/missing");
        const auto libraryFiles = library.files();
        check(libraryFiles.size() == 2 && libraryFiles[0].endsWith("Alpha.SWF") &&
                  libraryFiles[1].endsWith("zeta.swf"),
              "SWF library discovery mismatch");
        const auto libraryEntries = library.entries();
        check(libraryEntries.size() == 2 && libraryEntries[0].folder == "(root)" &&
                  libraryEntries[1].folder == "nested",
              "SWF library folder grouping mismatch");
        {
            nsr::TimerScheduler timers;
            int oneShot = 0, repeating = 0;
            timers.schedule(.1, false, [&] { ++oneShot; });
            auto id = timers.schedule(.05, true, [&] { ++repeating; });
            timers.advance(.2);
            check(oneShot == 1 && repeating == 4, "Timer scheduler dispatch failed");
            timers.cancel(id);
            timers.advance(.2);
            check(repeating == 4, "Timer cancellation failed");
            int restoredCallbacks = 0;
            nsr::TimerScheduler savedTimers;
            savedTimers.schedule(.1, false, [&] { ++restoredCallbacks; });
            const auto timerState = savedTimers.snapshot();
            nsr::TimerScheduler restoredTimers;
            restoredTimers.restoreSnapshot(timerState);
            restoredTimers.advance(.1);
            check(restoredCallbacks == 1, "Timer callback was not restored from state");
            nsr::TimerScheduler namedTimers;
            namedTimers.scheduleNamed(.1, false, "demo.callback", [] {});
            auto namedState = namedTimers.snapshot();
            int namedCallbacks = 0;
            nsr::TimerScheduler namedRestored;
            namedRestored.restoreSnapshot(namedState, [&namedCallbacks](const QString &name) {
                return name == "demo.callback" ? nsr::TimerScheduler::Callback([&namedCallbacks] {
                    ++namedCallbacks;
                }) : nsr::TimerScheduler::Callback{};
            });
            namedRestored.advance(.1);
            check(namedCallbacks == 1, "Named timer callback factory did not restore callback");
        }
        {
            nsr::AvmSession inputSession;
            for (int i = 0; i < 1025; ++i)
                inputSession.enqueueInput({"key:A", double(i), double(i + 1), true});
            auto queued = inputSession.takeInput();
            check(queued.size() == 1024 && queued.front().x == 1 && queued.back().x == 1024,
                  "Input queue limit did not discard the oldest event");
            inputSession.open(dir + "/square-C.swf");
            inputSession.pause();
            inputSession.enqueueInput({"mouse", 12, 7, true, 5});
            inputSession.advance(.01);
            check(inputSession.takeInput().size() == 1,
                  "Paused session consumed input unexpectedly");
            inputSession.enqueueInput({"mouse", 12, 7, true});
            inputSession.resume();
            inputSession.advance(.01);
            check(inputSession.takeInput().empty(), "Input event was not consumed on a frame");
            inputSession.enqueueInput({"key:A", 0, 0, true});
            inputSession.enqueueInput({"key:A", 0, 0, false});
            inputSession.enqueueInput({"key:A", 0, 0, true});
            check(inputSession.takeInput().size() == 3, "Key-repeat input sequence was not preserved");
            inputSession.setFocus(false);
            inputSession.enqueueInput({"key:B", 0, 0, true});
            inputSession.resume();
            inputSession.advance(.01);
            check(inputSession.focused == false && inputSession.takeInput().empty(),
                  "Unfocused keyboard input was not consumed safely");
            inputSession.pause();
            inputSession.enqueueInput({"mouse", 4.25, 9.75, true, 3});
            const auto inputStatePath = libraryRoot.path() + "/input-state.nsstate";
            inputSession.save(inputStatePath);
            nsr::AvmSession inputRestored;
            inputRestored.restore(inputStatePath);
            const auto restoredInput = inputRestored.takeInput();
            check(!inputRestored.focused && restoredInput.size() == 1 &&
                      restoredInput.front().modifiers == 3 &&
                      restoredInput.front().x == 4.25 && restoredInput.front().y == 9.75,
                  "Save state did not preserve focus and fractional queued input");

            // Recorded leo56 coordinates are subpixel (twip-derived). Replay must
            // keep them: truncating to 0 made the worker click at the viewport
            // origin while the reference clicked the authored button.
            const auto replayPath = libraryRoot.path() + "/fractional-input.jsonl";
            QFile replayFile(replayPath);
            check(replayFile.open(QIODevice::WriteOnly | QIODevice::Text),
                  "Could not write fractional input replay fixture");
            replayFile.write("{\"frame\":1,\"event\":\"mouse\",\"x\":249.01171875,"
                             "\"y\":223.8984375,\"pressed\":true}\n");
            replayFile.close();
            nsr::AvmSession replaySession;
            replaySession.loadInputReplay(replayPath);
            check(replaySession.replayQueue.size() == 1 &&
                      replaySession.replayQueue.front().second.x == 249.01171875 &&
                      replaySession.replayQueue.front().second.y == 223.8984375,
                  "Input replay truncated fractional pointer coordinates");

            // Input routes use the monotonic simulation frame, not the root playhead,
            // so a click on the same reference frame replays identically on both engines.
            const auto timedReplayPath = libraryRoot.path() + "/timed-input.jsonl";
            QFile timedReplay(timedReplayPath);
            check(timedReplay.open(QIODevice::WriteOnly | QIODevice::Text),
                  "Could not write timed input replay fixture");
            timedReplay.write("{\"frame\":2,\"event\":\"key:X\",\"x\":0,\"y\":0,"
                              "\"pressed\":true}\n");
            timedReplay.write("{\"frame\":3,\"event\":\"key:Y\",\"x\":0,\"y\":0,"
                              "\"pressed\":true}\n");
            timedReplay.close();
            nsr::AvmSession replayTimingSession;
            replayTimingSession.open(dir + "/square-C.swf");
            replayTimingSession.pause(nsr::PauseReason::Game);
            replayTimingSession.simulationFrameSequence = 2;
            replayTimingSession.loadInputReplay(timedReplayPath);
            replayTimingSession.advance(0.);
            check(replayTimingSession.replayQueue.size() == 1 &&
                      replayTimingSession.replayQueue.front().first == 3,
                  "Input replay did not fire on its recorded simulation frame");

            const auto recordPath = libraryRoot.path() + "/input-record.jsonl";
            qputenv("NSR_RECORD_INPUT", recordPath.toUtf8());
            nsr::AvmSession recordSession;
            recordSession.open(dir + "/square-C.swf");
            recordSession.simulationFrameSequence = 7;
            recordSession.enqueueInput({"mouse", 210, 345, true, 0, false});
            qunsetenv("NSR_RECORD_INPUT");
            const auto recorded = QJsonDocument::fromJson(bytes(recordPath)).object();
            recordSession.loadInputReplay(recordPath);
            const auto replayed = recordSession.replayQueue.empty()
                                      ? nsr::InputEvent{}
                                      : recordSession.replayQueue.front().second;
            check(recorded.value("frame").toDouble() == 7. &&
                      recorded.value("event").toString() == "mouse" &&
                      recorded.value("x").toDouble() == 210. &&
                      recorded.value("y").toDouble() == 345. &&
                      recorded.value("textinput").toBool() == false &&
                      !recordSession.replayQueue.empty() && replayed.x == 210. &&
                      replayed.y == 345. && !replayed.hasTextInput,
                  "Input recorder lost the frame, pointer coordinates, or key/text metadata");

            nsr::AvmSession checkpointSession;
            checkpointSession.open(dir + "/square-C.swf");
            checkpointSession.pause(nsr::PauseReason::Game);
            checkpointSession.tick = 49;
            checkpointSession.simulationFrameSequence = 50;
            const auto checkpointPath = libraryRoot.path() + "/checkpoint.sav";
            checkpointSession.save(checkpointPath);
            const auto checkpoint = QJsonDocument::fromJson(bytes(checkpointPath)).object();
            bool wallClockOk = false;
            checkpoint.value("wallClockMs").toString().toULongLong(&wallClockOk);
            nsr::AvmSession checkpointRestored;
            checkpointRestored.restore(checkpointPath);
            check(checkpoint.value("frame").toString() == "50" &&
                      checkpoint.value("simulationFrameSequence").toString() == "50" &&
                      checkpoint.contains("wallClockMs") && wallClockOk &&
                      checkpointRestored.tick == 49 &&
                      checkpointRestored.simulationFrameSequence == 50,
                  "Save state did not preserve one-based frame, input frame sequence, and wall clock");
        }
        {
            QStringList records;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&records](const nsr::LogRecord &record) {
                records << QString::fromStdString(record.scope + ":" + record.message);
            });
            logger.scoped("test").debug("scoped message");
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
            check(records.size() == 1 && records[0] == "test:scoped message",
                  "Scoped logger sink failed");
#else
            check(records.isEmpty(), "Compile-time diagnostic gate emitted a Debug log");
#endif
            auto logPath = libraryRoot.path() + "/runner.log";
            check(logger.setFile(logPath.toStdString()), "Logger file sink unavailable");
            logger.scoped("test").warn("file message");
            logger.closeFile();
            check(bytes(logPath).contains("file message"), "Logger file sink failed");
            logger.setSink({});
        }
        if (qEnvironmentVariableIsSet("NSR_TRACE_TEST_SESSION_OPEN")) {
            auto logger = nsr::Logger::global();
            auto traceMovie = std::make_shared<QString>();
            logger.setSink([traceMovie](const nsr::LogRecord &record) {
                if (record.scope == "session" && record.message.rfind("opening ", 0) == 0) {
                    *traceMovie = QString::fromStdString(record.message);
                    std::cerr << "[test.session] " << record.message << '\n';
                }
                if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_OPCODES") &&
                    traceMovie->contains("avm1-with-literals-demo.swf") &&
                    record.scope == "avm1.step")
                    std::cerr << "[test.avm1] " << record.message << '\n';
                if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE") &&
                    (record.scope == "avm1.queue" || record.scope == "avm1.target" ||
                     (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") &&
                      (record.scope == "session.entry" || record.scope == "session.timeline" ||
                       record.scope == "avm1.level"))) &&
                    (traceMovie->contains("queued-clone") ||
                     traceMovie->contains("late-hase") ||
                     traceMovie->contains("recurring-frame-entry")))
                    std::cerr << "[test.queue] " << record.scope << ":" << record.message << '\n';
            });
        }
        auto abc = nsr::Abc::parse(bytes(dir + "/numeric.abc"), "test");
        check(abc.methods.size() == 2 && abc.bodies.size() == 2, "ABC method count");
        {
            auto coerceAbc = nsr::Abc::parse(
                bytes(dir + "/avm2-coerce-u30-demo.abc"), "avm2-coerce-u30-demo");
            nsr::NativeCompiler compiler;
            const auto result = compiler.compile({coerceAbc});
            check(result.compiled == 2 && result.rejected == 0 &&
                      compiler.invoke(0, 1, {18.5}) == 18.5,
                  "AVM2 coerce did not consume its U30 multiname operand in native decoding");
            nsr::Avm2Interpreter interpreter(coerceAbc);
            check(nsr::avmNumber(interpreter.run(coerceAbc.bodies[1], {18.5})) == 18.5,
                  "AVM2 interpreter coerce U30 fixture disagreed with native decoding");
            auto truncated = coerceAbc;
            truncated.bodies[1].code = QByteArray::fromHex("d180");
            bool interpreterRejected = false;
            try {
                interpreter.run(truncated.bodies[1], {18.5});
            } catch (...) {
                interpreterRejected = true;
            }
            nsr::NativeCompiler truncatedCompiler;
            const auto truncatedResult = truncatedCompiler.compile({truncated});
            check(interpreterRejected && truncatedResult.rejected == 1,
                  "Truncated AVM2 coerce multiname U30 was not rejected");
        }
        {
            nsr::Abc lexicalAbc;
            lexicalAbc.names.push_back("undefined");
            lexicalAbc.names.push_back("MissingLibraryClass");
            nsr::Avm2Interpreter lexicalInterpreter(lexicalAbc);
            nsr::Body lexicalBody;
            lexicalBody.code = QByteArray::fromHex("600148");
            check(std::holds_alternative<std::monostate>(lexicalInterpreter.run(lexicalBody)),
                  "AVM2 getlex undefined resolved as an offline service placeholder");
            lexicalBody.code = QByteArray::fromHex("600248");
            const auto missingLibraryValue = lexicalInterpreter.run(lexicalBody);
            const auto missingLibrary = std::get_if<nsr::AvmObjectPtr>(&missingLibraryValue);
            check(missingLibrary && *missingLibrary &&
                      nsr::avmTruthy((*missingLibrary)->get("__offlineService")),
                  "Unknown AVM2 lexical name did not retain offline service fallback");
        }
        {
            nsr::Abc displayAbc;
            displayAbc.classInfo.push_back({"Root", "MovieClip", {}, 0, 0, {}, {}});
            displayAbc.methods.push_back({});
            displayAbc.bodies.push_back({0, 0, 1, 0, 0, 0, QByteArray::fromHex("47"), {}});
            nsr::Avm2Interpreter displayInterpreter(displayAbc);
            displayInterpreter.run(displayAbc.bodies.front());
            check(displayInterpreter.bootstrapDocumentClass("Root"),
                  "AVM2 document root bootstrap failed");
            const auto rootValue = displayInterpreter.globalProperty("root");
            const auto stageValue = displayInterpreter.globalProperty("stage");
            const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
            const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
            check(root && *root && stage && *stage && (*stage)->childCount() == 1 &&
                      std::get<nsr::AvmObjectPtr>((*root)->get("parent")) == *stage,
                  "AVM2 document root was not attached to the Stage display hierarchy");
        }
        {
            const auto stageRootAbc = nsr::Abc::parse(
                bytes(dir + "/document-root-stage-demo.abc"), "document-root-stage-demo");
            nsr::Avm2Interpreter stageRootInterpreter(stageRootAbc);
            stageRootInterpreter.setLinkedSymbols(
                {{"Root", nsr::AvmLinkedSymbol{19, QSizeF(304., 255.)}}});
            stageRootInterpreter.run(stageRootAbc.bodies.back());
            check(stageRootInterpreter.bootstrapDocumentClass("Root"),
                  "AVM2 document root with stage-reading initializer failed to bootstrap");
            const auto rootValue = stageRootInterpreter.globalProperty("root");
            const auto stageValue = stageRootInterpreter.globalProperty("stage");
            const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
            const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
            const auto stageDuringInit = root && *root ? (*root)->get("stageDuringInit")
                                                       : nsr::AvmValue{};
            const auto observedStage = root && *root
                                           ? std::get_if<nsr::AvmObjectPtr>(&stageDuringInit)
                                           : nullptr;
            check(root && *root && stage && *stage && observedStage && *observedStage == *stage,
                  "AVM2 document root did not expose Stage during its instance initializer");
            check(nsr::avmNumber((*root)->get("characterId")) == 19. &&
                      nsr::avmNumber((*root)->get("widthDuringInit")) == 304.,
                  "AVM2 linked display class did not receive its SWF bounds before initialization");
            check((*stage)->childCount() == 1 && (*root)->onStage(),
                  "AVM2 document root Stage context did not become an attached display root");
        }
        {
            nsr::Abc metricsAbc;
            nsr::Body metricsBody;
            metricsBody.code = QByteArray::fromHex("240548");
            metricsAbc.bodies.push_back(metricsBody);
            nsr::Avm2Interpreter metricsInterpreter(metricsAbc);
            metricsInterpreter.run(metricsAbc.bodies.front());
            check(metricsInterpreter.instructionDispatchCount() == 0,
                  "ABC dispatch metrics were active during ordinary interpretation");
            metricsInterpreter.setInstructionMetricsEnabled(true);
            metricsInterpreter.run(metricsAbc.bodies.front());
            check(metricsInterpreter.instructionDispatchCount() == 2,
                  "Opt-in ABC metrics did not count interpreted opcode dispatches");
        }
        {
            auto body = abc.bodies[1];
            body.code = QByteArray::fromHex("242a48");
            nsr::Avm2Interpreter interpreter(abc);
            check(nsr::avmNumber(interpreter.run(body, {18.5})) == 42.,
                  "AVM2 basic interpreter failed");
            nsr::Body extendedIntegerBody;
            extendedIntegerBody.locals = 3;
            extendedIntegerBody.code = QByteArray::fromHex("d1d29848");
            check(nsr::avmString(interpreter.run(
                      extendedIntegerBody, {QStringLiteral("left"), QStringLiteral("right")})) ==
                      "leftright",
                  "AVM2 canonical concat did not preserve string operand order");
            extendedIntegerBody.code = QByteArray::fromHex("24029548");
            check(nsr::avmString(interpreter.run(extendedIntegerBody)) == "number",
                  "AVM2 canonical typeof did not preserve the numeric type name");
            extendedIntegerBody.code = QByteArray::fromHex("d024011e48");
            check(nsr::avmString(interpreter.run(
                      extendedIntegerBody, {}, std::make_shared<nsr::AvmObject>())) == "1",
                  "AVM2 canonical nextname did not preserve object/index operand order");
            auto enumerationObject = std::make_shared<nsr::AvmObject>();
            enumerationObject->set("1", QStringLiteral("second"));
            extendedIntegerBody.code = QByteArray::fromHex("d024012348");
            check(nsr::avmString(interpreter.run(extendedIntegerBody, {}, enumerationObject)) ==
                      "second",
                  "AVM2 canonical nextvalue did not preserve object/index operand order");
            enumerationObject->set("length", 2.);
            extendedIntegerBody.code = QByteArray::fromHex("d024011f48");
            const auto hasNext = interpreter.run(extendedIntegerBody, {}, enumerationObject);
            check(std::get_if<bool>(&hasNext) && std::get<bool>(hasNext),
                  "AVM2 canonical hasnext did not return its availability flag");
            extendedIntegerBody.code = QByteArray::fromHex("2402c048");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 3.,
                  "AVM2 opcode 0xc0 increment_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402c148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 1.,
                  "AVM2 opcode 0xc1 decrement_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24029348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 1.,
                  "AVM2 opcode 0x93 decrement consumed a nonexistent operand");
            extendedIntegerBody.code = QByteArray::fromHex("24029048");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -2.,
                  "AVM2 opcode 0x90 negate did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24029148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 3.,
                  "AVM2 opcode 0x91 increment did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24015048");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -1.,
                  "AVM2 opcode 0x50 sxi1 did not sign extend its low bit");
            extendedIntegerBody.code = QByteArray::fromHex("d15148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {255.})) == -1.,
                  "AVM2 opcode 0x51 sxi8 did not sign extend its low byte");
            extendedIntegerBody.code = QByteArray::fromHex("d15248");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {32768.})) == -32768.,
                  "AVM2 opcode 0x52 sxi16 did not sign extend its low word");
            extendedIntegerBody.code = QByteArray::fromHex("c301d148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {3.})) == 2.,
                  "AVM2 opcode 0xc3 declocal_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402c448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -2.,
                  "AVM2 opcode 0xc4 negate_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("d1c048");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {2147483647.})) ==
                      -2147483648.,
                  "AVM2 opcode 0xc0 increment_i did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d1c148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-2147483648.})) ==
                      2147483647.,
                  "AVM2 opcode 0xc1 decrement_i did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d1c448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-2147483648.})) ==
                      -2147483648.,
                  "AVM2 opcode 0xc4 negate_i did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("c201d148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {2147483647.})) ==
                      -2147483648.,
                  "AVM2 opcode 0xc2 inclocal_i did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("c301d148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-2147483648.})) ==
                      2147483647.,
                  "AVM2 opcode 0xc3 declocal_i did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("24022403c548");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 5.,
                  "AVM2 opcode 0xc5 add_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24052402c648");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 3.,
                  "AVM2 opcode 0xc6 subtract_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24032404c748");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 12.,
                  "AVM2 opcode 0xc7 multiply_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("d1d19e48");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {2147483647.})) == -2.,
                  "AVM2 opcode 0x9e integer addition did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d124019e48");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {4294967295.})) == 0. &&
                      nsr::avmNumber(interpreter.run(extendedIntegerBody,
                                                     {std::numeric_limits<double>::quiet_NaN()})) ==
                          1. &&
                      nsr::avmNumber(interpreter.run(
                          extendedIntegerBody,
                          {std::numeric_limits<double>::infinity()})) == 1.,
                  "AVM2 integer arithmetic did not apply ToInt32 modulo and non-finite rules");
            extendedIntegerBody.code = QByteArray::fromHex("d124019f48");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-2147483648.})) ==
                      2147483647.,
                  "AVM2 opcode 0x9f integer subtraction did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d1d1c548");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {2147483647.})) == -2.,
                  "AVM2 opcode 0xc5 integer addition did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d12401c648");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-2147483648.})) ==
                      2147483647.,
                  "AVM2 opcode 0xc6 integer subtraction did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d1d1c748");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {65536.})) == 0.,
                  "AVM2 opcode 0xc7 integer multiplication did not wrap at 32 bits");
            extendedIntegerBody.code = QByteArray::fromHex("d17348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody,
                                                  {std::numeric_limits<double>::quiet_NaN()})) ==
                      0.,
                  "AVM2 convert_i did not map NaN to zero");
            extendedIntegerBody.code = QByteArray::fromHex("d17448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-1.})) == 4294967295.,
                  "AVM2 convert_u did not wrap negative values modulo 2^32");
            extendedIntegerBody.code = QByteArray::fromHex("d18348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody,
                                                  {std::numeric_limits<double>::infinity()})) ==
                      0.,
                  "AVM2 coerce_i did not map infinity to zero");
            extendedIntegerBody.code = QByteArray::fromHex("d18848");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {-1.})) == 4294967295.,
                  "AVM2 coerce_u did not wrap negative values modulo 2^32");
            extendedIntegerBody.code = QByteArray::fromHex("25800148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 128.,
                  "AVM2 pushshort did not consume its variable-length operand");
            extendedIntegerBody.code = QByteArray::fromHex("25808080800448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 1073741824.,
                  "AVM2 pushshort rejected the ASC U32 operand form");
            extendedIntegerBody.code = QByteArray::fromHex("25808080800848");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -2147483648.,
                  "AVM2 pushshort did not preserve ASC U32 signed conversion");
            nsr::Body scopeObjectBody;
            scopeObjectBody.locals = 1;
            for (int i = 0; i < 128; ++i)
                scopeObjectBody.code.append(QByteArray::fromHex("2030"));
            scopeObjectBody.code.append(QByteArray::fromHex("658048"));
            check(std::holds_alternative<nsr::AvmObjectPtr>(interpreter.run(scopeObjectBody)),
                  "AVM2 getscopeobject did not consume its U8 operand");
            extendedIntegerBody.code = QByteArray::fromHex("2402e348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 2.,
                  "AVM2 opcode 0xe3 convert_u did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402e248");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 2.,
                  "AVM2 opcode 0xe2 convert_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402e448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 2.,
                  "AVM2 opcode 0xe4 convert_d did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402e548");
            check(nsr::avmTruthy(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0xe5 convert_b did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242adf48");
            check(nsr::avmString(interpreter.run(extendedIntegerBody)) == "42",
                  "AVM2 opcode 0xdf convert_s did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("d848");
            check(std::holds_alternative<nsr::AvmObjectPtr>(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0xd8 getglobalscope did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("670048");
            check(std::holds_alternative<nsr::AvmObjectPtr>(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0x67 getouterscope did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2478242a48");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x78 checkfilter did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24018148");
            check(nsr::avmTruthy(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0x81 coerce_b did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x83 coerce_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x84 coerce_d did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8548");
            check(nsr::avmString(interpreter.run(extendedIntegerBody)) == "42",
                  "AVM2 opcode 0x85 coerce_s did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8848");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x88 coerce_u did not execute");
            nsr::Body latePropertyBody;
            latePropertyBody.locals = 2;
            latePropertyBody.code = QByteArray::fromHex("d12400240769d148");
            auto lateObject = std::make_shared<nsr::AvmObject>();
            const auto lateResult = interpreter.run(latePropertyBody, {nsr::AvmValue(lateObject)});
            check(std::get<nsr::AvmObjectPtr>(lateResult) == lateObject &&
                      nsr::avmNumber(lateObject->get("0")) == 7.,
                  "AVM2 opcode 0x69 setpropertylate did not execute");
            latePropertyBody.code = QByteArray::fromHex("d124006bd148");
            interpreter.run(latePropertyBody, {nsr::AvmValue(lateObject)});
            check(!lateObject->contains("0"), "AVM2 opcode 0x6b deletepropertylate did not execute");
            lateObject->setDictionaryValue(nsr::AvmValue(0.), 7.);
            interpreter.run(latePropertyBody, {nsr::AvmValue(lateObject)});
            check(!lateObject->containsDictionaryValue(nsr::AvmValue(0.)),
                  "AVM2 opcode 0x6b did not delete a typed Dictionary entry");
            auto arguments = abc;
            arguments.names.push_back("arguments");
            arguments.names.push_back("length");
            arguments.methods[1].flags = 0x01; // NEED_ARGUMENTS
            auto argumentsBody = arguments.bodies[1];
            argumentsBody.code.clear();
            argumentsBody.code.append(char(0x60));
            argumentsBody.code.append(char(arguments.names.size() - 2));
            argumentsBody.code.append(char(0x66));
            argumentsBody.code.append(char(arguments.names.size() - 1));
            argumentsBody.code.append(char(0x48));
            nsr::Avm2Interpreter argumentsInterpreter(arguments);
            const auto argumentCount = nsr::avmNumber(argumentsInterpreter.run(argumentsBody, {1., 2., 3.}));
            check(argumentCount == 3.,
                  ("AVM2 arguments object was not exposed to the method scope: " +
                   std::to_string(argumentCount))
                      .c_str());
            nsr::Body undefinedLocal;
            undefinedLocal.locals = 2;
            undefinedLocal.code = QByteArray::fromHex("d148");
            check(std::holds_alternative<std::monostate>(argumentsInterpreter.run(undefinedLocal)),
                  "AVM2 uninitialized object local did not evaluate as undefined");
            nsr::Body callableConstruct;
            callableConstruct.locals = 1;
            // newfunction produces an AvmCallable, and construct must accept
            // it even when the function returns a scalar (constructor calls
            // still produce an object instance in that case).
            callableConstruct.code = QByteArray::fromHex("4001420048");
            const auto callableInstance = argumentsInterpreter.run(callableConstruct);
            check(std::holds_alternative<nsr::AvmObjectPtr>(callableInstance) &&
                      std::get<nsr::AvmObjectPtr>(callableInstance),
                  "AVM2 construct did not accept a callable constructor");
            nsr::Body globalConstruct;
            globalConstruct.locals = 1;
            globalConstruct.code = QByteArray::fromHex("d8420048");
            const auto globalInstance = argumentsInterpreter.run(globalConstruct);
            check(std::holds_alternative<nsr::AvmObjectPtr>(globalInstance) &&
                      std::get<nsr::AvmObjectPtr>(globalInstance),
                  "AVM2 construct did not degrade an unresolved global operand");
            auto builtinConstruct = arguments;
            builtinConstruct.names.push_back("Array");
            nsr::Body builtinBody;
            builtinBody.locals = 1;
            builtinBody.code = QByteArray::fromHex("644a") +
                               QByteArray(1, char(builtinConstruct.names.size() - 1)) +
                               QByteArray::fromHex("0048"); // getglobalscope; constructprop Array; returnvalue
            nsr::Avm2Interpreter builtinInterpreter(builtinConstruct);
            const auto builtinArray = builtinInterpreter.run(builtinBody);
            const auto builtinObject = std::get_if<nsr::AvmObjectPtr>(&builtinArray);
            check(builtinObject && *builtinObject && nsr::avmNumber((*builtinObject)->get("length")) == 0.,
                  "AVM2 unqualified builtin constructprop did not resolve Array");
            nsr::Body objectReturn;
            objectReturn.locals = 1;
            objectReturn.code = QByteArray::fromHex("2048");
            check(std::holds_alternative<std::nullptr_t>(argumentsInterpreter.run(objectReturn)),
                  "AVM2 object return method did not preserve null");
            nsr::Body objectParameter;
            objectParameter.locals = 2;
            objectParameter.code = QByteArray::fromHex("d148");
            auto objectArgument = std::make_shared<nsr::AvmObject>();
            check(std::get<nsr::AvmObjectPtr>(argumentsInterpreter.run(
                      objectParameter, {nsr::AvmValue(objectArgument)})) == objectArgument,
                  "AVM2 object parameter method did not preserve the object value");
            nsr::Body jumpBody;
            jumpBody.locals = 1;
            jumpBody.code = QByteArray::fromHex("242a1003000024002948");
            check(nsr::avmNumber(argumentsInterpreter.run(jumpBody)) == 42.,
                  "AVM2 opcode 0x10 branch did not reach its target");
            nsr::Body negativeBranchTarget;
            negativeBranchTarget.locals = 1;
            negativeBranchTarget.code = QByteArray::fromHex("10f6ffff");
            nsr::Body oversizedBranchTarget;
            oversizedBranchTarget.locals = 1;
            oversizedBranchTarget.code = QByteArray::fromHex("100a0000");
            check(std::holds_alternative<std::monostate>(
                      argumentsInterpreter.run(negativeBranchTarget)) &&
                      std::holds_alternative<std::monostate>(
                          argumentsInterpreter.run(oversizedBranchTarget)),
                  "AVM2 relative branches outside the method were not safely recovered");
            nsr::Body truncatedBranch;
            truncatedBranch.locals = 1;
            truncatedBranch.code = QByteArray::fromHex("10");
            bool truncatedBranchStopped = false;
            try {
                argumentsInterpreter.run(truncatedBranch);
            } catch (const std::exception &error) {
                truncatedBranchStopped =
                    QString::fromUtf8(error.what()).contains("no return");
            }
            check(truncatedBranchStopped,
                  "Truncated AVM2 branch operand was not bounded at method end");
            const auto branchComparisonMovie =
                nsr::Movie::load(dir + "/branch-comparison-demo.swf");
            check(branchComparisonMovie && branchComparisonMovie->abc.size() == 1 &&
                      branchComparisonMovie->abc.front().bodies.size() == 1,
                  "Generated branch-comparison SWF did not load its ABC method");
            nsr::Avm2Interpreter branchComparisonInterpreter(
                branchComparisonMovie->abc.front());
            const auto &branchComparisonBody =
                branchComparisonMovie->abc.front().bodies.front();
            const auto equalEmptyStrings = branchComparisonInterpreter.run(
                branchComparisonBody, {QString(), QString()});
            check(nsr::avmNumber(equalEmptyStrings) == 0.,
                  "AVM2 ifne treated equal empty strings as unequal");
            const auto equalTextStrings = branchComparisonInterpreter.run(
                branchComparisonBody, {QString("profile"), QString("profile")});
            check(nsr::avmNumber(equalTextStrings) == 0.,
                  "AVM2 ifne numerically coerced equal strings");
            const auto unequalStrings = branchComparisonInterpreter.run(
                branchComparisonBody, {QString("profile"), QString("other")});
            check(nsr::avmNumber(unequalStrings) == 42.,
                  "AVM2 ifne failed to branch for unequal strings");
            const auto looseNumericString = branchComparisonInterpreter.run(
                branchComparisonBody, {QString("42"), 42.});
            check(nsr::avmNumber(looseNumericString) == 0.,
                  "AVM2 ifne did not use abstract equality for string and number");
            auto strictNotEqualBody = branchComparisonBody;
            strictNotEqualBody.code[2] = char(0x1a);
            const auto strictMixedTypes = branchComparisonInterpreter.run(
                strictNotEqualBody, {QString("42"), 42.});
            check(nsr::avmNumber(strictMixedTypes) == 42.,
                  "AVM2 ifstrictne treated string and number as equal");
            nsr::Body equalsBody;
            equalsBody.locals = 3;
            equalsBody.code = QByteArray::fromHex("d1d2ab48");
            check(nsr::avmTruthy(branchComparisonInterpreter.run(
                      equalsBody, {QString("42"), 42.})),
                  "AVM2 equals did not use abstract equality");
            equalsBody.code = QByteArray::fromHex("d1d2ac48");
            check(!nsr::avmTruthy(branchComparisonInterpreter.run(
                      equalsBody, {QString("42"), 42.})),
                  "AVM2 strictequals did not preserve operand types");
            nsr::Body legacyAddBody;
            legacyAddBody.locals = 1;
            legacyAddBody.code = QByteArray::fromHex("242a242b9a48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 85.,
                  "AVM2 opcode 0x9a legacy add did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9b48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == -1.,
                  "AVM2 opcode 0x9b legacy subtract did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9c48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 1806.,
                  "AVM2 opcode 0x9c legacy multiply did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9d48");
            check(std::abs(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) -
                           (42. / 43.)) < 1e-12,
                  "AVM2 opcode 0x9d legacy divide did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9e48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 85.,
                  "AVM2 opcode 0x9e integer add did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9f48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == -1.,
                  "AVM2 opcode 0x9f integer subtract did not execute");
            nsr::Body incrementLocalBody;
            incrementLocalBody.locals = 2;
            incrementLocalBody.code = QByteArray::fromHex("c201d148");
            check(nsr::avmNumber(argumentsInterpreter.run(incrementLocalBody, {3.})) == 4.,
                  "AVM2 opcode 0xc2 inclocal_i did not execute");
            legacyAddBody.code = QByteArray::fromHex("24082401a648");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 4.,
                  "AVM2 opcode 0xa6 right shift did not execute");
            legacyAddBody.code = QByteArray::fromHex("24052403a948");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 7.,
                  "AVM2 opcode 0xa9 bitwise or did not execute");
            legacyAddBody.code = QByteArray::fromHex("24052403aa48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 6.,
                  "AVM2 opcode 0xaa bitwise xor did not execute");
            nsr::Body budgetBody;
            budgetBody.locals = 1;
            budgetBody.code = QByteArray::fromHex("10fcffff");
            bool budgetRejected = false;
            try {
                argumentsInterpreter.run(budgetBody, {}, {}, 8);
            } catch (const std::exception &error) {
                budgetRejected = std::string(error.what()).find("instruction budget") !=
                                 std::string::npos;
            }
            check(budgetRejected, "AVM2 per-method instruction budget did not stop a loop");
            nsr::Body nopBody;
            nopBody.locals = 1;
            nopBody.code = QByteArray::fromHex("02242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(nopBody)) == 42.,
                  "AVM2 nop opcode did not preserve execution");
            nsr::Body debugMetadataBody;
            debugMetadataBody.locals = 1;
            debugMetadataBody.code = QByteArray::fromHex("f08001242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(debugMetadataBody)) == 42.,
                  "AVM2 debugline did not consume its U30 operand");
            debugMetadataBody.code = QByteArray::fromHex("f18001242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(debugMetadataBody)) == 42.,
                  "AVM2 debugfile did not consume its U30 operand");
            nsr::Body breakpointBody;
            breakpointBody.locals = 1;
            breakpointBody.code = QByteArray::fromHex("00242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(breakpointBody)) == 42.,
                  "AVM2 bkpt opcode did not preserve execution");
            nsr::Body breakpointLineBody;
            breakpointLineBody.locals = 1;
            breakpointLineBody.code = QByteArray::fromHex("0101242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(breakpointLineBody)) == 42.,
                  "AVM2 bkptline opcode did not consume its line operand");
            nsr::Body globalScopeBody;
            globalScopeBody.locals = 1;
            globalScopeBody.code = QByteArray::fromHex("6448");
            check(std::holds_alternative<nsr::AvmObjectPtr>(argumentsInterpreter.run(globalScopeBody)),
                  "AVM2 getglobalscope did not return the global object");
            const auto activated = argumentsInterpreter.globalProperty("ACTIVATED");
            check(std::holds_alternative<bool>(activated) && std::get<bool>(activated),
                  "AVM2 compatibility ACTIVATED global was not enabled");
            check(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("int"), {-2.75})) == -2. &&
                      nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("uint"), {-1.})) ==
                          4294967295. &&
                      nsr::avmTruthy(nsr::avmCall(argumentsInterpreter.globalProperty("isNaN"),
                                                  {std::numeric_limits<double>::quiet_NaN()})) &&
                      nsr::avmTruthy(nsr::avmCall(argumentsInterpreter.globalProperty("isFinite"), {4.5})),
                  "AVM2 numeric global built-ins were not installed correctly");
            check(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("parseInt"),
                                               {QString("-0x2a")})) == -42.,
                  "AVM2 parseInt hexadecimal parsing failed");
            check(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("parseInt"),
                                              {QString("101"), 2.})) == 5.,
                  "AVM2 parseInt radix parsing failed");
            check(std::abs(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("parseFloat"),
                                                        {QString("3.25")})) - 3.25) < 1e-12,
                  "AVM2 parseFloat parsing failed");
            nsr::Body namespaceBody;
            namespaceBody.locals = 1;
            namespaceBody.code = QByteArray::fromHex("0600242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(namespaceBody)) == 42.,
                  "AVM2 dxns namespace setup did not continue execution");
            nsr::Body namespaceStackBody;
            namespaceStackBody.locals = 1;
            namespaceStackBody.code = QByteArray::fromHex("240107242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(namespaceStackBody)) == 42.,
                  "AVM2 dxnslate namespace setup did not consume its value");
            nsr::Body killBody;
            killBody.locals = 1;
            killBody.code = QByteArray::fromHex("0800242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(killBody)) == 42.,
                  "AVM2 kill opcode did not continue execution");
            nsr::Body floatLoadBody;
            floatLoadBody.locals = 1;
            floatLoadBody.code = QByteArray::fromHex("240a0a48");
            check(nsr::avmNumber(argumentsInterpreter.run(floatLoadBody)) == 0.,
                  "AVM2 lf32x4 domain-memory fallback was not deterministic");
            nsr::Body floatStoreBody;
            floatStoreBody.locals = 1;
            floatStoreBody.code = QByteArray::fromHex("240a240b0b242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(floatStoreBody)) == 42.,
                  "AVM2 sf32x4 domain-memory fallback did not consume its operands");
            nsr::Body pushFloatBody;
            pushFloatBody.locals = 1;
            pushFloatBody.code = QByteArray::fromHex("2200242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(pushFloatBody)) == 42.,
                  "AVM2 pushfloat fallback did not preserve execution");
            nsr::Body loadByteBody;
            loadByteBody.locals = 1;
            loadByteBody.code = QByteArray::fromHex("240a35242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(loadByteBody)) == 42.,
                  "AVM2 li8 domain-memory fallback did not preserve execution");
            nsr::Body storeShortBody;
            storeShortBody.locals = 1;
            storeShortBody.code = QByteArray::fromHex("240a240b3b242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(storeShortBody)) == 42.,
                  "AVM2 si16 domain-memory fallback did not consume its operands");
            nsr::Body floatScalarLoadBody;
            floatScalarLoadBody.locals = 1;
            floatScalarLoadBody.code = QByteArray::fromHex("240a38242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(floatScalarLoadBody)) == 42.,
                  "AVM2 lf32 domain-memory fallback did not preserve execution");
            nsr::Body doubleScalarLoadBody;
            doubleScalarLoadBody.locals = 1;
            doubleScalarLoadBody.code = QByteArray::fromHex("240a39242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(doubleScalarLoadBody)) == 42.,
                  "AVM2 lf64 domain-memory fallback did not preserve execution");
            nsr::Body scalarStoreBody;
            scalarStoreBody.locals = 1;
            scalarStoreBody.code = QByteArray::fromHex("240a240b3d242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(scalarStoreBody)) == 42.,
                  "AVM2 sf32 domain-memory fallback did not consume its operands");
            nsr::Body decimalBody;
            decimalBody.locals = 1;
            decimalBody.code = QByteArray::fromHex("3300242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(decimalBody)) == 42.,
                  "AVM2 pushdecimal fallback did not preserve execution");
            nsr::Body deleteDescendantsBody;
            deleteDescendantsBody.locals = 1;
            deleteDescendantsBody.code = QByteArray::fromHex("240a5b00242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(deleteDescendantsBody)) == 42.,
                  "AVM2 deldescendants fallback did not preserve execution");
            QFile activationAbcFile(dir + "/activation-trait-demo.abc");
            check(activationAbcFile.open(QIODevice::ReadOnly),
                  "Generated activation-trait ABC fixture was missing");
            const auto activationAbc = nsr::Abc::parse(activationAbcFile.readAll(),
                                                       "activation-trait-demo");
            const auto activationBody = activationAbc.bodies.at(1);
            check((activationAbc.methods[1].flags & 0x02) &&
                      activationBody.activationTraits.size() == 1,
                  "ABC parser did not retain NEED_ACTIVATION or body traits");
            nsr::Avm2Interpreter activationInterpreter(activationAbc);
            const auto activationValue = activationInterpreter.run(activationBody);
            const auto activationObject = std::get_if<nsr::AvmObjectPtr>(&activationValue);
            check(activationObject && *activationObject &&
                      std::holds_alternative<std::monostate>((*activationObject)->get("activationValue")),
                  "AVM2 newactivation did not return an object with its activation traits");
            auto invalidActivationBody = activationBody;
            invalidActivationBody.method = 0;
            bool rejectedUnflaggedActivation = false;
            try {
                activationInterpreter.run(invalidActivationBody);
            } catch (const std::exception &) {
                rejectedUnflaggedActivation = true;
            }
            check(rejectedUnflaggedActivation,
                  "AVM2 newactivation without NEED_ACTIVATION was not rejected");
            auto callbackAbc = abc;
            callbackAbc.bodies.clear();
            nsr::Body callbackCaller;
            callbackCaller.method = 0;
            callbackCaller.locals = 1;
            callbackCaller.code = QByteArray::fromHex("4001410048");
            nsr::Body callbackBody;
            callbackBody.method = 1;
            callbackBody.locals = 2;
            callbackBody.code = QByteArray::fromHex("242a48");
            callbackAbc.bodies = {callbackCaller, callbackBody};
            nsr::Avm2Interpreter callbackInterpreter(callbackAbc);
            check(nsr::avmNumber(callbackInterpreter.run(callbackCaller)) == 42.,
                  "AVM2 newfunction callback did not execute");
            nsr::NativeCompiler callbackJit;
            const auto callbackPlan = callbackJit.compile({callbackAbc});
            check(callbackPlan.interpreted >= 1 && callbackPlan.rejected == 0,
                  "AVM2 newfunction method did not use the interpreter fallback");
            callbackCaller.code = QByteArray::fromHex("40015500410148");
            callbackBody.code = QByteArray::fromHex("d148");
            callbackAbc.bodies = {callbackCaller, callbackBody};
            nsr::Avm2Interpreter objectCallbackInterpreter(callbackAbc);
            const auto objectCallback = objectCallbackInterpreter.run(callbackCaller);
            check(std::holds_alternative<nsr::AvmObjectPtr>(objectCallback),
                  "AVM2 callable fallback did not preserve object arguments/returns");
            nsr::Body handled;
            handled.locals = 1;
            handled.code = QByteArray::fromHex("a0242a48");
            handled.handlers.push_back({0, 1, 1, 0, 0});
            check(nsr::avmNumber(interpreter.run(handled)) == 42.,
                  "AVM2 exception handler did not recover from a runtime error");
            nsr::Body unhandled = handled;
            unhandled.handlers.clear();
            bool uncaught = false;
            try {
                interpreter.run(unhandled);
            } catch (...) {
                uncaught = true;
            }
            check(uncaught, "AVM2 uncaught runtime error was swallowed");
            nsr::Body thrown;
            thrown.locals = 1;
            thrown.code = QByteArray::fromHex("240703242a48");
            thrown.handlers.push_back({0, 3, 3, 0, 0});
            check(nsr::avmNumber(interpreter.run(thrown)) == 42.,
                  "AVM2 throw opcode did not dispatch to its handler");
            auto typedAbc = abc;
            typedAbc.names.resize(2);
            typedAbc.names[1] = "Number";
            nsr::Avm2Interpreter typedInterpreter(typedAbc);
            auto typedThrow = thrown;
            typedThrow.handlers.clear();
            typedThrow.handlers.push_back({0, 3, 3, 1, 0});
            check(nsr::avmNumber(typedInterpreter.run(typedThrow)) == 42.,
                  "Typed AVM2 exception handler did not match thrown Number");
            typedThrow.handlers[0].type = 2;
            typedAbc.names.push_back("String");
            nsr::Avm2Interpreter mismatchedInterpreter(typedAbc);
            bool mismatchedEscaped = false;
            try {
                mismatchedInterpreter.run(typedThrow);
            } catch (...) {
                mismatchedEscaped = true;
            }
            check(mismatchedEscaped, "Typed AVM2 exception handler caught the wrong type");
            nsr::Body rethrown = thrown;
            rethrown.code = QByteArray::fromHex("240703032a48");
            bool rethrowEscaped = false;
            try {
                interpreter.run(rethrown);
            } catch (...) {
                rethrowEscaped = true;
            }
            check(rethrowEscaped, "AVM2 rethrow was swallowed");
            nsr::Body nestedHandlers;
            nestedHandlers.locals = 1;
            nestedHandlers.code = QByteArray::fromHex("240703242a48241848");
            nestedHandlers.handlers.push_back({0, 4, 6, 0, 0});
            nestedHandlers.handlers.push_back({0, 3, 3, 0, 0});
            check(nsr::avmNumber(interpreter.run(nestedHandlers)) == 42.,
                  "Nested AVM2 handler did not select the innermost range");
            nsr::Body cleanupHandler;
            cleanupHandler.locals = 2;
            cleanupHandler.code = QByteArray::fromHex("24070324016301240148");
            cleanupHandler.handlers.push_back({0, 3, 3, 0, 0});
            check(nsr::avmNumber(interpreter.run(cleanupHandler)) == 1.,
                  "AVM2 cleanup handler did not preserve final state");
            nsr::Body cleanupRethrow = cleanupHandler;
            cleanupRethrow.code = QByteArray::fromHex("2407032401630124010348");
            bool cleanupRethrew = false;
            try {
                interpreter.run(cleanupRethrow);
            } catch (...) {
                cleanupRethrew = true;
            }
            check(cleanupRethrew, "AVM2 cleanup handler failed to rethrow");
            auto object = std::make_shared<nsr::AvmObject>();
            object->set("score", 42.);
            check(object->contains("score") && nsr::avmNumber(object->get("score")) == 42.,
                  "AVM2 object property storage failed");
            auto namedClip = std::make_shared<nsr::AvmObject>();
            namedClip->set("name", QStringLiteral("main"));
            namedClip->set("__timelineInstanceName", QStringLiteral("main"));
            check(!namedClip->hasAvm1Property("name") &&
                      std::holds_alternative<std::monostate>(
                          namedClip->getAvm1Property("name")),
                  "A timeline instance name leaked into AVM1 variable scope");
            namedClip->setAvm1Property("name", QStringLiteral("guest"));
            auto restoredNamedClip = std::make_shared<nsr::AvmObject>();
            restoredNamedClip->restoreSnapshot(namedClip->snapshot());
            check(restoredNamedClip->hasAvm1Property("name") &&
                      nsr::avmString(restoredNamedClip->getAvm1Property("name")) == "guest" &&
                      nsr::avmString(restoredNamedClip->get("__timelineInstanceName")) == "main",
                  "A script name variable did not shadow instance-name metadata in state restore");
            check(restoredNamedClip->removeAvm1Property("name") &&
                      !restoredNamedClip->hasAvm1Property("name") &&
                      nsr::avmString(restoredNamedClip->get("name")) == "main",
                  "Deleting a script name variable removed the clip's instance identity");
            namedClip->setAvm1Property("name", std::monostate{});
            restoredNamedClip->restoreSnapshot(namedClip->snapshot());
            check(restoredNamedClip->hasAvm1Property("name") &&
                      std::holds_alternative<std::monostate>(
                          restoredNamedClip->getAvm1Property("name")),
                  "An explicit undefined name variable was lost in state restore");
            auto namespaceAbc = abc;
            namespaceAbc.names.resize(2);
            namespaceAbc.names[1] = "game::score";
            nsr::Body namespaceGet;
            namespaceGet.locals = 2;
            namespaceGet.code = QByteArray::fromHex("d1660148");
            nsr::Avm2Interpreter namespaceInterpreter(namespaceAbc);
            check(nsr::avmNumber(namespaceInterpreter.run(namespaceGet, {object})) == 42.,
                  "Qualified AVM2 property lookup failed");
            nsr::Body namespaceSet = namespaceGet;
            namespaceSet.code = QByteArray::fromHex("d124096101d1660148");
            check(nsr::avmNumber(namespaceInterpreter.run(namespaceSet, {object})) == 9. &&
                      nsr::avmNumber(object->get("score")) == 9.,
                  "Qualified AVM2 property assignment failed");
            int eventCount = 0;
            object->addEventListener("mouseDown", [&eventCount](const std::vector<double> &values) {
                if (values.size() == 3 && values[0] == 12. && values[1] == 7. && values[2] == 1.)
                    ++eventCount;
                return 0.;
            });
            check(object->dispatchEvent("mouseDown", {12., 7., 1.}) == 1 && eventCount == 1,
                  "AVM2 event listener dispatch failed");
            int recursiveEvents = 0;
            object->addEventListener("recursive", [&object, &recursiveEvents](const std::vector<double> &) {
                ++recursiveEvents;
                object->dispatchEvent("recursive");
                return 0.;
            });
            object->dispatchEvent("recursive");
            check(recursiveEvents == 256,
                  "Recursive event dispatch did not stop at the bounded depth");
            auto parent = std::make_shared<nsr::AvmObject>();
            auto child = std::make_shared<nsr::AvmObject>();
            QStringList eventOrder;
            int lifecycleEvents = 0;
            child->addEventListener("added", [&lifecycleEvents](const std::vector<double> &) {
                ++lifecycleEvents;
                return 0.;
            });
            child->addEventListener("removed", [&lifecycleEvents](const std::vector<double> &) {
                ++lifecycleEvents;
                return 0.;
            });
            parent->addEventListener("change", [&eventOrder](const std::vector<double> &) {
                eventOrder << "parent";
                return 0.;
            });
            child->addEventListener("change", [&eventOrder](const std::vector<double> &) {
                eventOrder << "child-1";
                return 0.;
            });
            child->addEventListener("change", [&eventOrder](const std::vector<double> &) {
                eventOrder << "child-2";
                return 0.;
            });
            auto duplicateListener = [&eventOrder](const std::vector<double> &) {
                eventOrder << "duplicate";
                return 0.;
            };
            child->addEventListener("duplicate", duplicateListener);
            child->addEventListener("duplicate", duplicateListener);
            check(child->dispatchEvent("duplicate") == 2 &&
                      eventOrder == QStringList{"duplicate", "duplicate"},
                  "Duplicate listener registration behavior changed unexpectedly");
            eventOrder.clear();
            parent->addChild(child);
            check(lifecycleEvents == 1, "Display child added lifecycle event failed");
            check(child->dispatchEvent("change") == 3 &&
                      eventOrder == QStringList{"child-1", "child-2", "parent"},
                  "AVM2 event bubbling or listener order failed");
            eventOrder.clear();
            check(child->dispatchEvent("change", {}, true) == 3 &&
                      eventOrder == QStringList{"parent", "child-1", "child-2"},
                  "AVM2 event capture order failed");
            parent->removeEventListener("change");
            eventOrder.clear();
            check(child->dispatchEvent("change") == 2 &&
                      eventOrder == QStringList{"child-1", "child-2"},
                  "AVM2 listener removal failed");
            check(!parent->hasEventListener("change"), "Event listener presence tracking failed");
            parent->set("name", QString("root"));
            child->set("x", 17.);
            parent->set("metadata", child);
            const auto displaySnapshot = parent->snapshot();
            auto restoredParent = std::make_shared<nsr::AvmObject>();
            auto restoredChild = std::make_shared<nsr::AvmObject>();
            restoredParent->addChild(restoredChild);
            restoredParent->restoreSnapshot(displaySnapshot);
            check(nsr::avmString(restoredParent->get("name")) == "root" &&
                      nsr::avmNumber(restoredChild->get("x")) == 17. &&
                      std::get<nsr::AvmObjectPtr>(restoredParent->get("metadata")) != nullptr &&
                      nsr::avmNumber(std::get<nsr::AvmObjectPtr>(restoredParent->get("metadata"))
                                         ->get("x")) == 17.,
                  "Display tree snapshot did not restore nested properties");
            auto secondChild = std::make_shared<nsr::AvmObject>();
            parent->addChildAt(secondChild, 0);
            check(parent->childAt(0) == secondChild && parent->childIndex(child) == 1,
                  "Display child insertion or index lookup failed");
            parent->swapChildren(child, secondChild);
            check(parent->childAt(0) == child, "Display child swap failed");
            check(parent->removeChildAt(0) == child && parent->childCount() == 1,
                  "Display child removal failed");
            check(lifecycleEvents == 2, "Display child removed lifecycle event failed");
            parent->removeChildren();
            check(parent->childCount() == 0 &&
                      std::holds_alternative<std::monostate>(secondChild->get("parent")),
                  "Display removeChildren failed");
            object->set("add", nsr::AvmFunction([](const std::vector<double> &values) {
                            return values.size() == 2 ? values[0] + values[1] : -1.;
                        }));
            check(nsr::avmNumber(nsr::avmCall(object->get("add"), {2., 3.})) == 5.,
                  "AVM2 function property dispatch failed");
            auto dispatchAbc = abc;
            auto dispatch = dispatchAbc.bodies[1];
            dispatch.locals = 2;
            dispatch.code = QByteArray::fromHex("d12402240346010248");
            dispatchAbc.names.resize(2);
            dispatchAbc.names[1] = "add";
            nsr::Avm2Interpreter dispatcher(dispatchAbc);
            check(nsr::avmNumber(dispatcher.run(dispatch, {object})) == 5.,
                  "AVM2 callproperty opcode failed");
            dispatch.code = QByteArray::fromHex("d1240224034c010248");
            check(nsr::avmNumber(dispatcher.run(dispatch, {object})) == 5.,
                  "AVM2 callproplex opcode failed");
            auto mathAbc = abc;
            mathAbc.names.resize(3);
            mathAbc.names[1] = "Math";
            mathAbc.names[2] = "sqrt";
            auto mathBody = mathAbc.bodies[1];
            mathBody.locals = 1;
            mathBody.code = QByteArray::fromHex("6001240946020148");
            nsr::Avm2Interpreter mathInterpreter(mathAbc);
            check(nsr::avmNumber(mathInterpreter.run(mathBody)) == 3.,
                  "AVM2 Math builtin dispatch failed");
            const auto mathObject = std::get<nsr::AvmObjectPtr>(mathInterpreter.globalProperty("Math"));
            check(std::abs(nsr::avmNumber(nsr::avmCall(mathObject->get("atan"), {1.})) -
                              std::atan(1.)) < 1e-12 &&
                      std::abs(nsr::avmNumber(nsr::avmCall(mathObject->get("asin"), {.5})) -
                              std::asin(.5)) < 1e-12 &&
                      std::abs(nsr::avmNumber(nsr::avmCall(mathObject->get("acos"), {.5})) -
                              std::acos(.5)) < 1e-12 &&
                      nsr::avmNumber(nsr::avmCall(mathObject->get("log10"), {100.})) == 2.,
                  "AVM2 extended Math built-ins were not installed correctly");
            auto randomAbc = abc;
            randomAbc.names.resize(3);
            randomAbc.names[1] = "Math";
            randomAbc.names[2] = "random";
            auto randomBody = mathBody;
            randomBody.code = QByteArray::fromHex("600146020048");
            nsr::Avm2Interpreter randomInterpreter(randomAbc);
            const auto randomA = nsr::avmNumber(randomInterpreter.run(randomBody));
            const auto randomState = randomInterpreter.snapshot();
            const auto randomB = nsr::avmNumber(randomInterpreter.run(randomBody));
            randomInterpreter.restoreSnapshot(randomState);
            check(randomA != randomB &&
                      nsr::avmNumber(randomInterpreter.run(randomBody)) == randomB,
                  "Deterministic Math.random state did not restore");
            nsr::ClassInfo baseInfo;
            baseInfo.name = "Base";
            nsr::ClassInfo childInfo;
            childInfo.name = "Child";
            childInfo.interfaces = {"ISelectable"};
            auto base = std::make_shared<nsr::AvmClass>(baseInfo);
            auto childClass = std::make_shared<nsr::AvmClass>(childInfo, base);
            auto instance = childClass->construct();
            check(childClass->inherits("Child") && childClass->inherits("Base") &&
                      childClass->inherits("ISelectable") && instance->type() == childClass,
                  "AVM2 class inheritance model failed");
            auto classAbc = abc;
            classAbc.names.resize(2);
            classAbc.names[1] = "Thing";
            nsr::ClassInfo thingInfo;
            thingInfo.name = "Thing";
            thingInfo.instanceInitializer = 1;
            classAbc.classInfo = {thingInfo};
            auto classBody = classAbc.bodies[1];
            classBody.locals = 1;
            classBody.code = QByteArray::fromHex("644a010048");
            classAbc.bodies[1].locals = 1;
            classAbc.bodies[1].code = QByteArray::fromHex("d0242a610147");
            nsr::Avm2Interpreter classInterpreter(classAbc);
            auto instanceValue = classInterpreter.run(classBody);
            auto constructed = std::get<nsr::AvmObjectPtr>(instanceValue);
            check(constructed != nullptr && nsr::avmNumber(constructed->get("Thing")) == 42.,
                  "AVM2 constructprop failed");
            check(constructed->contains("addEventListener") &&
                      constructed->contains("dispatchEvent") &&
                      constructed->contains("hasEventListener"),
                  "AVM2 constructed instances did not expose EventDispatcher methods");
            nsr::Abc superConstructorAbc;
            superConstructorAbc.names = {QString(), "fromGrandparent", "fromParent"};
            nsr::ClassInfo grandparentInfo;
            grandparentInfo.name = "Grandparent";
            grandparentInfo.base = "flash.display::Sprite";
            grandparentInfo.instanceInitializer = 0;
            grandparentInfo.classInitializer = 3;
            nsr::ClassInfo parentInfo;
            parentInfo.name = "Parent";
            parentInfo.base = "Grandparent";
            parentInfo.instanceInitializer = 1;
            parentInfo.classInitializer = 4;
            nsr::ClassInfo derivedInfo;
            derivedInfo.name = "Derived";
            derivedInfo.base = "Parent";
            derivedInfo.instanceInitializer = 2;
            derivedInfo.classInitializer = 5;
            superConstructorAbc.classInfo = {grandparentInfo, parentInfo, derivedInfo};
            nsr::Body grandparentInitializer;
            grandparentInitializer.method = 0;
            grandparentInitializer.locals = 1;
            grandparentInitializer.code = QByteArray::fromHex("d0242a610147");
            nsr::Body parentInitializer;
            parentInitializer.method = 1;
            parentInitializer.locals = 1;
            parentInitializer.code = QByteArray::fromHex("d04900d0242b610247");
            nsr::Body derivedInitializer;
            derivedInitializer.method = 2;
            derivedInitializer.locals = 1;
            derivedInitializer.code = QByteArray::fromHex("d0490047");
            superConstructorAbc.bodies = {
                grandparentInitializer, parentInitializer, derivedInitializer};
            nsr::Avm2Interpreter superConstructorInterpreter(superConstructorAbc);
            nsr::Body initializeSuperRuntime;
            initializeSuperRuntime.locals = 1;
            initializeSuperRuntime.code = QByteArray::fromHex("47");
            superConstructorInterpreter.run(initializeSuperRuntime);
            const auto derived = superConstructorInterpreter.instantiateClass("Derived");
            check(derived && nsr::avmNumber(derived->get("fromGrandparent")) == 42. &&
                      nsr::avmNumber(derived->get("fromParent")) == 43.,
                  "AVM2 constructsuper did not run each superclass initializer once");
            const auto chainMovie = nsr::Movie::load(dir + "/constructsuper-chain-demo.swf");
            check(chainMovie && chainMovie->abc.size() == 1,
                  "Generated constructsuper chain SWF did not load its ABC");
            nsr::Avm2Interpreter fixtureSuperInterpreter(chainMovie->abc.front());
            fixtureSuperInterpreter.run(chainMovie->abc.front().bodies.at(4));
            const auto fixtureDerived = fixtureSuperInterpreter.instantiateClass("Derived");
            check(fixtureDerived &&
                      nsr::avmNumber(fixtureDerived->get("fromGrandparent")) == 42. &&
                      nsr::avmNumber(fixtureDerived->get("fromParent")) == 43.,
                  "SWF-backed three-level constructsuper chain did not initialize all classes");
            const auto overrideMovie = nsr::Movie::load(dir + "/trait-override-demo.swf");
            check(overrideMovie && overrideMovie->abc.size() == 1 &&
                      overrideMovie->abc.front().classInfo.size() == 2,
                  "Generated trait override SWF did not load its classes");
            nsr::Avm2Interpreter overrideInterpreter(overrideMovie->abc.front());
            overrideInterpreter.run(overrideMovie->abc.front().bodies.at(6));
            const auto baseScreen = overrideInterpreter.instantiateClass("BaseScreen");
            const auto derivedScreen = overrideInterpreter.instantiateClass("DerivedScreen");
            const auto baseStart = baseScreen
                                       ? nsr::avmNumber(nsr::avmCall(baseScreen->get("Start"), {}))
                                       : -1.;
            const auto derivedStart = derivedScreen
                                          ? nsr::avmNumber(nsr::avmCall(derivedScreen->get("Start"), {}))
                                          : -1.;
            const auto overrideFailure =
                "Derived AVM2 method trait did not override the inherited method (base=" +
                std::to_string(baseStart) + ", derived=" + std::to_string(derivedStart) + ")";
            check(baseScreen && derivedScreen &&
                      baseStart == 42. && derivedStart == 84.,
                  overrideFailure.c_str());
            const auto staticTraitMovie = nsr::Movie::load(dir + "/static-trait-demo.swf");
            check(staticTraitMovie && staticTraitMovie->abc.size() == 1 &&
                      staticTraitMovie->abc.front().classInfo.size() == 1,
                  "Generated static-trait SWF did not load its ABC class");
            nsr::Avm2Interpreter staticTraitInterpreter(staticTraitMovie->abc.front());
            staticTraitInterpreter.run(staticTraitMovie->abc.front().bodies.at(3));
            const auto staticClassValue = staticTraitInterpreter.globalProperty("StaticFixture");
            const auto staticClass = std::get_if<nsr::AvmObjectPtr>(&staticClassValue);
            const auto staticCounter = staticClass && *staticClass
                                           ? nsr::avmNumber((*staticClass)->get("counter"))
                                           : -1.;
            const auto readCounter = staticClass && *staticClass
                                         ? nsr::avmNumber(nsr::avmCall(
                                               (*staticClass)->get("readCounter"), {}))
                                         : -1.;
            const auto staticTraitFailure =
                "AVM2 class initializer/static method did not share its class object (slot=" +
                std::to_string(staticCounter) + ", getter=" +
                std::to_string(readCounter) + ")";
            check(staticClass && *staticClass && staticCounter == 42. && readCounter == 42.,
                  staticTraitFailure.c_str());
            auto underscoredClassAbc = classAbc;
            underscoredClassAbc.names[1] = "_-fX";
            underscoredClassAbc.classInfo[0].name = "_-fX";
            underscoredClassAbc.bodies[1].code = QByteArray::fromHex("d0242a610147");
            nsr::Avm2Interpreter underscoredClassInterpreter(underscoredClassAbc);
            nsr::Body underscoredConstruct;
            underscoredConstruct.locals = 1;
            underscoredConstruct.code = QByteArray::fromHex("644a010048");
            const auto underscoredValue = underscoredClassInterpreter.run(underscoredConstruct);
            const auto underscoredInstance = std::get_if<nsr::AvmObjectPtr>(&underscoredValue);
            check(underscoredInstance && *underscoredInstance && (*underscoredInstance)->type() &&
                      (*underscoredInstance)->type()->metadata().name == "_-fX" &&
                      nsr::avmNumber((*underscoredInstance)->get("_-fX")) == 42.,
                  "AVM2 constructprop altered an unqualified underscore-prefixed class name");
            auto spriteClassAbc = abc;
            nsr::ClassInfo spriteLayerInfo;
            spriteLayerInfo.name = "SpriteLayer3";
            spriteLayerInfo.base = "flash.display::Sprite";
            spriteLayerInfo.instanceInitializer = 1;
            spriteClassAbc.classInfo = {spriteLayerInfo};
            spriteClassAbc.bodies[1].code = QByteArray::fromHex("47");
            nsr::Avm2Interpreter spriteClassInterpreter(spriteClassAbc);
            nsr::Body initializeSpriteRuntime;
            initializeSpriteRuntime.locals = 1;
            initializeSpriteRuntime.code = QByteArray::fromHex("47");
            spriteClassInterpreter.run(initializeSpriteRuntime);
            const auto spriteLayer = spriteClassInterpreter.instantiateClass("SpriteLayer3");
            check(spriteLayer && nsr::avmNumber(spriteLayer->get("x")) == 0. &&
                      nsr::avmNumber(spriteLayer->get("y")) == 0. &&
                      nsr::avmNumber(spriteLayer->get("scaleX")) == 1. &&
                      nsr::avmNumber(spriteLayer->get("scaleY")) == 1.,
                  "AVM2 Sprite-derived instances did not receive finite display transforms");
            auto geometryAbc = abc;
            geometryAbc.names.resize(3);
            geometryAbc.names[1] = "flash.geom::Point";
            geometryAbc.names[2] = "flash.geom::Rectangle";
            nsr::Avm2Interpreter geometryInterpreter(geometryAbc);
            nsr::Body pointBody;
            pointBody.locals = 1;
            pointBody.code = QByteArray::fromHex("64240324054a010248");
            auto point = std::get<nsr::AvmObjectPtr>(geometryInterpreter.run(pointBody));
            check(point && nsr::avmNumber(point->get("x")) == 3. &&
                      nsr::avmNumber(point->get("y")) == 5.,
                  "Point builtin construction failed");
            check(std::abs(nsr::avmNumber(nsr::avmCall(point->get("length"), {})) - std::sqrt(34.)) <
                      .001,
                  "Point length method failed");
            nsr::avmCall(point->get("offset"), {2., -1.});
            check(nsr::avmNumber(point->get("x")) == 5. && nsr::avmNumber(point->get("y")) == 4.,
                  "Point offset method failed");
            nsr::Body rectangleBody;
            rectangleBody.locals = 1;
            rectangleBody.code = QByteArray::fromHex("6424012402240324044a020448");
            auto rectangle = std::get<nsr::AvmObjectPtr>(geometryInterpreter.run(rectangleBody));
            check(rectangle && nsr::avmNumber(rectangle->get("x")) == 1. &&
                      nsr::avmNumber(rectangle->get("y")) == 2. &&
                      nsr::avmNumber(rectangle->get("width")) == 3. &&
                      nsr::avmNumber(rectangle->get("height")) == 4.,
                  "Rectangle builtin construction failed");
            check(nsr::avmTruthy(nsr::avmCall(rectangle->get("contains"), {2., 3.})) &&
                      !nsr::avmTruthy(nsr::avmCall(rectangle->get("contains"), {4., 3.})),
                  "Rectangle contains method failed");
            nsr::avmCall(rectangle->get("inflate"), {1., 2.});
            check(nsr::avmNumber(rectangle->get("x")) == 0. &&
                      nsr::avmNumber(rectangle->get("height")) == 8.,
                  "Rectangle inflate method failed");
            auto eventAbc = abc;
            eventAbc.names.resize(2);
            eventAbc.names[1] = "flash.events::Event";
            eventAbc.strings = {QString(), QString("click")};
            nsr::Avm2Interpreter eventInterpreter(eventAbc);
            nsr::Body eventBody;
            eventBody.locals = 1;
            eventBody.code = QByteArray::fromHex("642c0126264a010348");
            auto eventObject = std::get<nsr::AvmObjectPtr>(eventInterpreter.run(eventBody));
            check(!std::holds_alternative<std::monostate>(eventInterpreter.globalProperty("addEventListener")),
                  "AVM2 global EventDispatcher methods were not installed");
            auto startupAbc = eventAbc;
            startupAbc.names = {QString("mouseDown"), QString("addEventListener"), QString("hit")};
            startupAbc.strings = {QString(), QString("mouseDown")};
            startupAbc.methods.resize(2);
            startupAbc.methods[0].result = 0;
            startupAbc.methods[1].result = 0;
            startupAbc.methods[1].params = {0};
            nsr::Body startupInit;
            startupInit.method = 0;
            startupInit.locals = 1;
            startupInit.maxStack = 3;
            startupInit.code = QByteArray::fromHex("d02c01400146010247");
            nsr::Body startupCallback;
            startupCallback.method = 1;
            startupCallback.locals = 2;
            startupCallback.maxStack = 1;
            startupCallback.code = QByteArray::fromHex("d0242a610247");
            startupAbc.bodies = {startupInit, startupCallback};
            nsr::Avm2Interpreter startupInterpreter(startupAbc);
            startupInterpreter.run(startupInit);
            auto timelineTarget = startupInterpreter.instantiateClass("MovieClip");
            bool timelineEnterFrame = false;
            timelineTarget->set("__timelineOwner", 1.);
            timelineTarget->set("__timelinePlaced", false);
            timelineTarget->addEventListener("enterFrame", [&timelineEnterFrame](const std::vector<double> &) {
                timelineEnterFrame = true;
                return 0.;
            });
            check(startupInterpreter.dispatchGlobalEvent("enterFrame", {1.}) == 0 &&
                      !timelineEnterFrame,
                  "Offstage timeline instance received ENTER_FRAME");
            timelineTarget->set("__timelinePlaced", true);
            check(startupInterpreter.dispatchGlobalEvent("enterFrame", {2.}) == 1 &&
                      timelineEnterFrame,
                  "Onstage timeline instance did not receive ENTER_FRAME");
            auto stageRoot = std::make_shared<nsr::AvmObject>();
            stageRoot->set("isStage", true);
            stageRoot->setOnStage(true, stageRoot);
            auto displayRoot = std::make_shared<nsr::AvmObject>();
            int rootStageEntries = 0;
            displayRoot->addEventListener("addedToStage", [&rootStageEntries](const std::vector<double> &) {
                ++rootStageEntries;
                return 0.;
            });
            stageRoot->addChild(displayRoot);
            auto delayedClip = std::make_shared<nsr::AvmObject>();
            delayedClip->set("__timelineOwner", 2.);
            delayedClip->set("__timelinePlaced", false);
            auto delayedGrandchild = std::make_shared<nsr::AvmObject>();
            int grandchildStageEntries = 0;
            int grandchildStageRemovals = 0;
            delayedGrandchild->addEventListener(
                "addedToStage", [&grandchildStageEntries](const std::vector<double> &) {
                    ++grandchildStageEntries;
                    return 0.;
                });
            delayedGrandchild->addEventListener(
                "removedFromStage", [&grandchildStageRemovals](const std::vector<double> &) {
                    ++grandchildStageRemovals;
                    return 0.;
                });
            delayedClip->addChild(delayedGrandchild);
            int childStageEntries = 0;
            int childStageRemovals = 0;
            delayedClip->addEventListener("addedToStage", [&childStageEntries](const std::vector<double> &) {
                ++childStageEntries;
                return 0.;
            });
            delayedClip->addEventListener("removedFromStage", [&childStageRemovals](const std::vector<double> &) {
                ++childStageRemovals;
                return 0.;
            });
            displayRoot->addChild(delayedClip);
            check(rootStageEntries == 1 && childStageEntries == 0 && !delayedClip->onStage(),
                  "Offstage timeline child received stage membership on attachment");
            delayedClip->set("__timelinePlaced", true);
            delayedClip->setOnStage(displayRoot->onStage(), stageRoot);
            check(childStageEntries >= 1 && delayedClip->onStage() &&
                      std::get<nsr::AvmObjectPtr>(delayedClip->get("stage")) == stageRoot &&
                      grandchildStageEntries == 1 && delayedGrandchild->onStage(),
                  "Timeline child entering the active display list missed addedToStage");
            const auto childStageEntriesAfterEntry = childStageEntries;
            delayedClip->setOnStage(displayRoot->onStage(), stageRoot);
            check(childStageEntries == childStageEntriesAfterEntry && grandchildStageEntries == 1,
                  "Unchanged stage membership repeated addedToStage events");
            delayedClip->set("__timelinePlaced", false);
            delayedClip->setOnStage(false);
            check(childStageRemovals >= 1 && grandchildStageRemovals == 1 &&
                      !delayedClip->onStage() && !delayedGrandchild->onStage(),
                  "Timeline child leaving the active display list missed removedFromStage");
            check(startupInterpreter.dispatchGlobalEvent("mouseDown", {100., 100.}) == 1 &&
                      nsr::avmNumber(startupInterpreter.globalProperty("hit")) == 42.,
                  "AVM2 startup listener did not receive global pointer input");
            startupAbc.names[0] = "UnknownDisplayTarget";
            nsr::Avm2Interpreter placeholderInterpreter(startupAbc);
            auto placeholderInit = startupInit;
            placeholderInit.code = QByteArray::fromHex("60002c01400146010247");
            placeholderInterpreter.run(placeholderInit);
            const auto placeholderValue =
                placeholderInterpreter.globalProperty("UnknownDisplayTarget");
            const auto placeholder = std::get_if<nsr::AvmObjectPtr>(&placeholderValue);
            check(placeholder && *placeholder && (*placeholder)->contains("addEventListener") &&
                      (*placeholder)->dispatchEvent("mouseDown", {100., 100.}) == 1 &&
                      nsr::avmNumber(placeholderInterpreter.globalProperty("hit")) == 42.,
                  "Unresolved AVM2 display target did not retain EventDispatcher behavior");
            nsr::avmCall(eventObject->get("preventDefault"), {});
            nsr::avmCall(eventObject->get("stopPropagation"), {});
            check(nsr::avmString(eventObject->get("type")) == "click" &&
                      nsr::avmTruthy(eventObject->get("bubbles")) &&
                      nsr::avmTruthy(eventObject->get("defaultPrevented")) &&
                      nsr::avmTruthy(eventObject->get("propagationStopped")),
                  "Event builtin construction failed");
            auto stringAbc = abc;
            stringAbc.names.resize(2);
            stringAbc.names[1] = "trim";
            stringAbc.strings = {QString(), QString("  This is a Test  ")};
            nsr::Avm2Interpreter stringInterpreter(stringAbc);
            nsr::Body stringBody;
            stringBody.locals = 1;
            stringBody.code = QByteArray::fromHex("2c0146010048");
            check(nsr::avmString(stringInterpreter.run(stringBody)) == "This is a Test",
                  "String trim method failed");
            auto stringBuiltins = abc;
            stringBuiltins.names.resize(2);
            stringBuiltins.names[1] = "concat";
            stringBuiltins.strings = {QString(), QString("This is"), QString(" a Test")};
            nsr::Avm2Interpreter stringBuiltinInterpreter(stringBuiltins);
            nsr::Body concatBody;
            concatBody.locals = 1;
            // "This is".concat(" a Test")
            concatBody.code = QByteArray::fromHex("2c012c0246010148");
            check(nsr::avmString(stringBuiltinInterpreter.run(concatBody)) == "This is a Test",
                  "String concat method failed");
            auto startsWith = stringBuiltins;
            startsWith.names[1] = "startsWith";
            nsr::Avm2Interpreter startsWithInterpreter(startsWith);
            nsr::Body startsWithBody;
            startsWithBody.locals = 1;
            startsWithBody.code = QByteArray::fromHex("2c012c0146010148");
            check(nsr::avmTruthy(startsWithInterpreter.run(startsWithBody)),
                  "String startsWith method failed");
            auto array = std::make_shared<nsr::AvmObject>();
            array->set("length", 3.);
            array->set("0", 1.);
            array->set("1", 2.);
            array->set("2", 3.);
            auto arrayAbc = abc;
            arrayAbc.names.resize(2);
            arrayAbc.names[1] = "map";
            nsr::Avm2Interpreter arrayInterpreter(arrayAbc);
            nsr::Body arrayBody;
            arrayBody.locals = 3;
            arrayBody.code = QByteArray::fromHex("d1d246010148");
            auto doubled = nsr::AvmFunction([](const std::vector<double> &values) {
                return values.empty() ? 0. : values.front() * 2.;
            });
            auto mapped = std::get<nsr::AvmObjectPtr>(
                arrayInterpreter.run(arrayBody, {array, doubled}));
            check(mapped && nsr::avmNumber(mapped->get("length")) == 3. &&
                      nsr::avmNumber(mapped->get("1")) == 4.,
                  "Array map callback method failed");
            auto reduceAbc = abc;
            reduceAbc.names.resize(2);
            reduceAbc.names[1] = "reduce";
            nsr::Avm2Interpreter reduceInterpreter(reduceAbc);
            nsr::Body reduceBody;
            reduceBody.locals = 4;
            reduceBody.code = QByteArray::fromHex("d1d2d346010248");
            auto sum = nsr::AvmFunction([](const std::vector<double> &values) {
                return values.size() < 2 ? 0. : values[0] + values[1];
            });
            check(nsr::avmNumber(reduceInterpreter.run(reduceBody, {array, sum, 0.})) == 6.,
                  "Array reduce callback method failed");
            auto lastIndexAbc = abc;
            lastIndexAbc.names.resize(2);
            lastIndexAbc.names[1] = "lastIndexOf";
            nsr::Avm2Interpreter lastIndexInterpreter(lastIndexAbc);
            nsr::Body lastIndexBody;
            lastIndexBody.locals = 3;
            lastIndexBody.code = QByteArray::fromHex("d1d246010148");
            check(nsr::avmNumber(lastIndexInterpreter.run(lastIndexBody, {array, 2.})) == 1.,
                  "Array lastIndexOf method failed");
            auto concatAbc = abc;
            concatAbc.names.resize(2);
            concatAbc.names[1] = "concat";
            nsr::Avm2Interpreter concatInterpreter(concatAbc);
            nsr::Body concatArrayBody;
            concatArrayBody.locals = 3;
            concatArrayBody.code = QByteArray::fromHex("d1d246010148");
            auto nestedArray = std::make_shared<nsr::AvmObject>();
            nestedArray->set("0", 4.);
            nestedArray->set("length", 1.);
            const auto concatenated = std::get<nsr::AvmObjectPtr>(
                concatInterpreter.run(concatArrayBody, {array, nestedArray}));
            check(concatenated && nsr::avmNumber(concatenated->get("length")) == 4. &&
                      nsr::avmNumber(concatenated->get("3")) == 4.,
                  "Array concat did not flatten array arguments");
            auto textAbc = abc;
            textAbc.names.resize(2);
            textAbc.names[1] = "flash.text::TextField";
            nsr::Avm2Interpreter textInterpreter(textAbc);
            nsr::Body textBody;
            textBody.locals = 1;
            textBody.code = QByteArray::fromHex("644a010048");
            auto textField = std::get<nsr::AvmObjectPtr>(textInterpreter.run(textBody));
            textField->set("text", QString("This is a Test"));
            textField->set("maxChars", 5.);
            textField->set("restrict", QString("This is a Test!"));
            textField->set("displayAsPassword", true);
            textField->set("text", QString("This is a Test!"));
            check(nsr::avmString(textField->get("text")) == "This " &&
                      nsr::avmString(textField->get("displayText")) == "*****",
                  "TextField editing restrictions failed");
            textField->set("displayAsPassword", false);
            textField->set("maxChars", 0.);
            textField->set("restrict", std::monostate{});
            textField->set("text", QString("This is a Test"));
            nsr::avmCall(textField->get("setFocus"), {});
            check(nsr::avmTruthy(textField->get("focused")), "TextField focus failed");
            textField->set("text", QString("This is a Test"));
            check(nsr::avmNumber(textField->get("textWidth")) == 112. &&
                      nsr::avmNumber(textField->get("textHeight")) == 16.,
                  "TextField metrics failed");
            nsr::avmCall(textField->get("render"), {});
            check(nsr::avmTruthy(textField->get("rendered")) &&
                      nsr::avmString(textField->get("renderedText")) == "This is a Test",
                  "TextField rendering state failed");
            nsr::avmCall(textField->get("setSelection"), {1., 6.});
            check(nsr::avmString(textField->get("text")) == "This is a Test" &&
                      textField->contains("appendText") && textField->contains("setTextFormat") &&
                      textField->contains("defaultTextFormat") &&
                      textField->contains("replaceSelectedText") &&
                      nsr::avmNumber(nsr::avmCall(textField->get("getLineLength"), {0.})) == 14. &&
                      nsr::avmNumber(textField->get("selectionEndIndex")) == 6.,
                  "TextField builtin construction failed");
            textAbc.names[1] = "flash.text::TextFormat";
            nsr::Avm2Interpreter textFormatInterpreter(textAbc);
            auto textFormat = std::get<nsr::AvmObjectPtr>(textFormatInterpreter.run(textBody));
            check(nsr::avmNumber(textFormat->get("size")) == 12. &&
                      nsr::avmString(textFormat->get("align")) == "left" &&
                      nsr::avmNumber(textFormat->get("leading")) == 0.,
                  "TextFormat builtin construction failed");
            textAbc.names[1] = "flash.display::SimpleButton";
            nsr::Avm2Interpreter buttonInterpreter(textAbc);
            auto button = std::get<nsr::AvmObjectPtr>(buttonInterpreter.run(textBody));
            int buttonEvents = 0;
            button->addEventListener("mouseDown", nsr::AvmFunction([&buttonEvents](const std::vector<double> &) {
                ++buttonEvents;
                return 0.;
            }));
            button->set("enabled", false);
            nsr::avmCall(button->get("setState"), {2.});
            check(!nsr::avmTruthy(button->get("enabled")) && button->contains("hitTestState") &&
                      button->contains("useHandCursor") && nsr::avmString(button->get("state")) == "down",
                  "SimpleButton builtin construction failed");
            check(buttonEvents == 1, "SimpleButton state event failed");
            nsr::avmCall(button->get("requestFocus"), {});
            check(nsr::avmTruthy(button->get("focused")), "SimpleButton focus failed");
            nsr::avmCall(button->get("clearFocus"), {});
            check(!nsr::avmTruthy(button->get("focused")), "SimpleButton focus clear failed");
            textAbc.names[1] = "flash.media::SoundTransform";
            nsr::Avm2Interpreter soundTransformInterpreter(textAbc);
            auto soundTransform =
                std::get<nsr::AvmObjectPtr>(soundTransformInterpreter.run(textBody));
            soundTransform->set("volume", .5);
            check(nsr::avmNumber(soundTransform->get("volume")) == .5 &&
                      nsr::avmNumber(soundTransform->get("pan")) == 0.,
                  "SoundTransform builtin construction failed");
            textAbc.names[1] = "flash.utils::Dictionary";
            nsr::Avm2Interpreter dictionaryInterpreter(textAbc);
            auto dictionary = std::get<nsr::AvmObjectPtr>(dictionaryInterpreter.run(textBody));
            dictionary->set("answer", 42.);
            check(nsr::avmNumber(dictionary->get("answer")) == 42. &&
                      !nsr::avmTruthy(dictionary->get("weakKeys")),
                  "Dictionary builtin construction failed");
            nsr::avmCall(dictionary->get("setKey"), {7., 99.});
            check(nsr::avmNumber(nsr::avmCall(dictionary->get("getKey"), {7.})) == 99.,
                  "Dictionary primitive key lookup failed");
            nsr::avmCall(dictionary->get("removeKey"), {7.});
            auto keyObject = std::make_shared<nsr::AvmObject>();
            dictionary->setDictionaryValue(keyObject, 123.);
            check(dictionary->containsDictionaryValue(keyObject) &&
                      nsr::avmNumber(dictionary->dictionaryValue(keyObject)) == 123.,
                  "Dictionary object identity key lookup failed");
            auto sameShapeDifferentObject = std::make_shared<nsr::AvmObject>();
            check(!dictionary->containsDictionaryValue(sameShapeDifferentObject),
                  "Dictionary object keys were compared by value");
            dictionary->removeDictionaryValue(keyObject);
            check(!dictionary->containsDictionaryValue(keyObject),
                  "Dictionary object identity key removal failed");
            textAbc.names[1] = "Date";
            nsr::Avm2Interpreter dateInterpreter(textAbc);
            auto date = std::get<nsr::AvmObjectPtr>(dateInterpreter.run(textBody));
            const auto timestamp = nsr::avmNumber(nsr::avmCall(date->get("getTime"), {}));
            check(timestamp > 0. && nsr::avmNumber(nsr::avmCall(date->get("valueOf"), {})) == timestamp,
                  "Date builtin construction failed");
            textAbc.names[1] = "flash.filters::GlowFilter";
            nsr::Avm2Interpreter filterInterpreter(textAbc);
            auto glow = std::get<nsr::AvmObjectPtr>(filterInterpreter.run(textBody));
            check(nsr::avmNumber(glow->get("blurX")) == 6. &&
                      !nsr::avmTruthy(glow->get("knockout")),
                  "GlowFilter builtin construction failed");
            textAbc.names[1] = "flash.filters::DropShadowFilter";
            nsr::Avm2Interpreter shadowInterpreter(textAbc);
            auto shadow = std::get<nsr::AvmObjectPtr>(shadowInterpreter.run(textBody));
            check(nsr::avmNumber(shadow->get("distance")) == 4. &&
                      nsr::avmNumber(shadow->get("angle")) == 45.,
                  "DropShadowFilter builtin construction failed");
            auto timerAbc = abc;
            timerAbc.names.resize(2);
            timerAbc.names[1] = "flash.utils::Timer";
            nsr::Avm2Interpreter timerInterpreter(timerAbc);
            nsr::Body timerBody;
            timerBody.locals = 1;
            timerBody.code = QByteArray::fromHex("644a010048");
            auto timer = std::get<nsr::AvmObjectPtr>(timerInterpreter.run(timerBody));
            check(timer && timer->contains("start") && timer->contains("stop") &&
                      nsr::avmNumber(timer->get("currentCount")) == 0.,
                  "Timer builtin construction failed");
            timer->set("delay", 10.);
            timer->set("repeatCount", 2.);
            int timerEvents = 0;
            timer->addEventListener("timer", [&timerEvents](const std::vector<double> &) {
                ++timerEvents;
                return 0.;
            });
            nsr::avmCall(timer->get("start"), {});
            check(timerInterpreter.snapshot().value("timers").toArray().size() == 1,
                  "AVM2 timer metadata was not included in the runtime snapshot");
            timerInterpreter.queueGlobalEvent("queuedTest", {7.});
            const auto queuedState = timerInterpreter.snapshot();
            check(queuedState.value("pendingEvents").toArray().size() == 1,
                  "Pending AVM2 event was not serialized");
            timerInterpreter.restoreSnapshot(queuedState);
            timerInterpreter.advanceTimers(0.);
            check(timerInterpreter.snapshot().value("pendingEvents").toArray().isEmpty(),
                  "Restored pending AVM2 event was not drained");
            timerInterpreter.advanceTimers(.011);
            check(timerEvents == 1 && nsr::avmNumber(timer->get("currentCount")) == 1. &&
                      nsr::avmTruthy(timer->get("running")),
                  "Timer dispatch behavior failed");
            nsr::avmCall(timer->get("stop"), {});
            timerInterpreter.advanceTimers(.025);
            check(timerEvents == 1 && !nsr::avmTruthy(timer->get("running")),
                  "Timer stop behavior failed");
            auto byteAbc = abc;
            byteAbc.names.resize(2);
            byteAbc.names[1] = "flash.utils::ByteArray";
            nsr::Avm2Interpreter byteInterpreter(byteAbc);
            auto byteArray = std::get<nsr::AvmObjectPtr>(byteInterpreter.run(timerBody));
            nsr::avmCall(byteArray->get("writeByte"), {255.});
            nsr::avmCall(byteArray->get("writeByte"), {7.});
            check(nsr::avmNumber(byteArray->get("length")) == 2. &&
                      nsr::avmNumber(byteArray->get("bytesAvailable")) == 2.,
                  "ByteArray write metadata failed");
            check(nsr::avmNumber(nsr::avmCall(byteArray->get("readUnsignedByte"), {})) == 255. &&
                      nsr::avmNumber(nsr::avmCall(byteArray->get("readUnsignedByte"), {})) == 7. &&
                      nsr::avmNumber(byteArray->get("bytesAvailable")) == 0.,
                  "ByteArray read behavior failed");
            nsr::avmCall(byteArray->get("clear"), {});
            nsr::avmCall(byteArray->get("writeBoolean"), {1.});
            nsr::avmCall(byteArray->get("writeShort"), {-1234.});
            nsr::avmCall(byteArray->get("writeInt"), {-123456.});
            check(nsr::avmNumber(nsr::avmCall(byteArray->get("readBoolean"), {})) == 1. &&
                      nsr::avmNumber(nsr::avmCall(byteArray->get("readShort"), {})) == -1234. &&
                      nsr::avmNumber(nsr::avmCall(byteArray->get("readInt"), {})) == -123456.,
                  "ByteArray numeric primitive behavior failed");
            auto matrixAbc = abc;
            matrixAbc.names.resize(2);
            matrixAbc.names[1] = "flash.geom::Matrix";
            nsr::Avm2Interpreter matrixInterpreter(matrixAbc);
            auto matrix = std::get<nsr::AvmObjectPtr>(matrixInterpreter.run(timerBody));
            nsr::avmCall(matrix->get("translate"), {4., 5.});
            nsr::avmCall(matrix->get("scale"), {2., 3.});
            check(nsr::avmNumber(matrix->get("tx")) == 4. &&
                      nsr::avmNumber(matrix->get("ty")) == 5. &&
                      nsr::avmNumber(matrix->get("a")) == 2. &&
                      nsr::avmNumber(matrix->get("d")) == 3.,
                  "Matrix transform methods failed");
            auto colorAbc = abc;
            colorAbc.names.resize(2);
            colorAbc.names[1] = "flash.geom::ColorTransform";
            nsr::Avm2Interpreter colorInterpreter(colorAbc);
            auto colorTransform = std::get<nsr::AvmObjectPtr>(colorInterpreter.run(timerBody));
            check(nsr::avmNumber(colorTransform->get("redMultiplier")) == 1. &&
                      nsr::avmNumber(colorTransform->get("alphaOffset")) == 0.,
                  "ColorTransform defaults failed");
            nsr::avmCall(colorTransform->get("concat"), {2., 1., 1., 1., 4., 0., 0., 0.});
            check(nsr::avmNumber(colorTransform->get("redMultiplier")) == 2. &&
                      nsr::avmNumber(colorTransform->get("redOffset")) == 4.,
                  "ColorTransform concat failed");
            auto bitmapAbc = abc;
            bitmapAbc.names.resize(2);
            bitmapAbc.names[1] = "flash.display::BitmapData";
            nsr::Avm2Interpreter bitmapInterpreter(bitmapAbc);
            auto bitmapData = std::get<nsr::AvmObjectPtr>(bitmapInterpreter.run(timerBody));
            bitmapData->set("width", 8.);
            bitmapData->set("height", 8.);
            bitmapData->set("fillColor", double(0xff0a0b0cu));
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {0., 0.})) == 0xff0a0b0c &&
                      nsr::avmNumber(nsr::avmCall(bitmapData->get("hitTest"), {7., 7.})) == 1.,
                  "BitmapData fill and hit testing failed");
            nsr::avmCall(bitmapData->get("setPixel32"), {2., 3., double(0xff112233u)});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {2., 3.})) == 0xff112233,
                  "BitmapData pixel round-trip failed");
            nsr::avmCall(bitmapData->get("fillRect"), {0., 0., 2., 2., double(0xffaabbccu)});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {1., 1.})) == 0xffaabbcc,
                  "BitmapData fillRect failed");
            nsr::avmCall(bitmapData->get("copyPixels"), {1., 1., 1., 1., 3., 3.});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {3., 3.})) == 0xffaabbcc,
                  "BitmapData copyPixels failed");
            nsr::avmCall(bitmapData->get("draw"), {1., 1., double(0xff010203u), 4., 4.});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {4., 4.})) == 0xff010203,
                  "BitmapData draw failed");
            nsr::avmCall(bitmapData->get("lock"), {});
            check(nsr::avmTruthy(bitmapData->get("locked")), "BitmapData lock failed");
            nsr::avmCall(bitmapData->get("unlock"), {});
            nsr::avmCall(bitmapData->get("dispose"), {});
            check(!nsr::avmTruthy(bitmapData->get("locked")) &&
                      nsr::avmTruthy(bitmapData->get("disposed")) &&
                      nsr::avmNumber(bitmapData->get("width")) == 0.,
                  "BitmapData dispose lifecycle failed");
            auto sharedAbc = abc;
            sharedAbc.names.resize(2);
            sharedAbc.names[1] = "flash.net::SharedObject";
            nsr::Avm2Interpreter sharedInterpreter(sharedAbc);
            sharedInterpreter.setAssetRoot(libraryRoot.path());
            auto shared = std::get<nsr::AvmObjectPtr>(sharedInterpreter.run(timerBody));
            auto sharedData = std::get<nsr::AvmObjectPtr>(shared->get("data"));
            sharedData->set("score", 42.);
            check(nsr::avmNumber(sharedData->get("score")) == 42. &&
                      nsr::avmNumber(nsr::avmCall(shared->get("flush"), {})) == 0.,
                  "SharedObject data or flush failed");
            nsr::avmCall(shared->get("clear"), {});
            check(!sharedData->contains("score"), "SharedObject clear failed");
            sharedData->set("score", 73.);
            nsr::avmCall(shared->get("flush"), {});
            nsr::Avm2Interpreter sharedRestoredInterpreter(sharedAbc);
            sharedRestoredInterpreter.setAssetRoot(libraryRoot.path());
            auto sharedRestored = std::get<nsr::AvmObjectPtr>(sharedRestoredInterpreter.run(timerBody));
            auto restoredSharedData = std::get<nsr::AvmObjectPtr>(sharedRestored->get("data"));
            check(nsr::avmNumber(restoredSharedData->get("score")) == 73.,
                  "SharedObject offline persistence failed");
            nsr::avmCall(sharedRestored->get("clear"), {});
            sharedAbc.names.push_back("getLocal");
            nsr::Body sharedStaticBody;
            sharedStaticBody.locals = 1;
            sharedStaticBody.code = QByteArray::fromHex("600146020048");
            const auto sharedStatic = sharedInterpreter.run(sharedStaticBody);
            const auto sharedStaticObject = std::get_if<nsr::AvmObjectPtr>(&sharedStatic);
            const auto sharedStaticDataValue =
                sharedStaticObject && *sharedStaticObject ? (*sharedStaticObject)->get("data") : nsr::AvmValue{};
            check(sharedStaticObject && *sharedStaticObject &&
                      std::get_if<nsr::AvmObjectPtr>(&sharedStaticDataValue),
                  "SharedObject.getLocal static fallback did not return local state");
            auto netAbc = abc;
            netAbc.names.resize(2);
            netAbc.names[1] = "flash.net::URLRequest";
            netAbc.strings = {QString(), QString("https://example.invalid/game.swf")};
            nsr::Avm2Interpreter requestInterpreter(netAbc);
            nsr::Body requestBody;
            requestBody.locals = 1;
            requestBody.code = QByteArray::fromHex("642c014a010148");
            auto request = std::get<nsr::AvmObjectPtr>(requestInterpreter.run(requestBody));
            const auto requestHeaders = request ? request->get("requestHeaders") : nsr::AvmValue{};
            check(request && nsr::avmString(request->get("url")) ==
                          "https://example.invalid/game.swf" &&
                      nsr::avmString(request->get("method")) == "GET" &&
                      std::get_if<nsr::AvmObjectPtr>(&requestHeaders),
                  "URLRequest builtin construction failed");
            netAbc.names[1] = "flash.net::URLVariables";
            netAbc.strings[1] = "score=42&mode=arcade&encoded=a=b";
            nsr::Avm2Interpreter variablesInterpreter(netAbc);
            auto variables = std::get<nsr::AvmObjectPtr>(variablesInterpreter.run(requestBody));
            check(variables && nsr::avmString(variables->get("score")) == "42" &&
                      nsr::avmString(variables->get("mode")) == "arcade" &&
                      nsr::avmString(variables->get("encoded")) == "a=b",
                  "URLVariables query parsing failed");
            auto serializedAbc = netAbc;
            serializedAbc.names.resize(3);
            serializedAbc.names[2] = "toString";
            nsr::Avm2Interpreter serializedVariablesInterpreter(serializedAbc);
            nsr::Body serializedVariablesBody = requestBody;
            serializedVariablesBody.code = QByteArray::fromHex("642c014a010146020048");
            const auto serializedVariables = serializedVariablesInterpreter.run(serializedVariablesBody);
            check(nsr::avmString(serializedVariables) == "encoded=a%3Db&mode=arcade&score=42",
                  "URLVariables serialization failed");
            netAbc.names[1] = "flash.net::URLLoader";
            nsr::Avm2Interpreter loaderInterpreter(netAbc);
            auto loader = std::get<nsr::AvmObjectPtr>(loaderInterpreter.run(timerBody));
            int ioErrors = 0;
            loader->addEventListener("ioError", [&ioErrors](const std::vector<double> &) {
                ++ioErrors;
                return 0.;
            });
            nsr::avmCall(loader->get("load"), {});
            check(loader && ioErrors == 1 && nsr::avmNumber(loader->get("bytesLoaded")) == 0.,
                  "URLLoader offline failure path failed");
            check(nsr::avmNumber(loader->get("status")) == 404. &&
                      nsr::avmString(loader->get("error")) == "local resource not found",
                  "URLLoader local failure status was not retained");
            loader->set("url", QString("https://example.invalid/remote.json"));
            nsr::avmCall(loader->get("load"), {});
            check(nsr::avmString(loader->get("error")).contains("wayback-replay") &&
                      nsr::avmNumber(loader->get("status")) == 0.,
                  "URLLoader archive candidates were not exposed on offline failure");
            QFile localResource(libraryRoot.path() + "/loader-resource.txt");
            check(localResource.open(QIODevice::WriteOnly), "Cannot create local URLLoader fixture");
            localResource.write("offline fixture");
            localResource.close();
            nsr::Avm2Interpreter localLoaderInterpreter(netAbc);
            localLoaderInterpreter.setAssetRoot(libraryRoot.path());
            auto localLoader = std::get<nsr::AvmObjectPtr>(localLoaderInterpreter.run(timerBody));
            localLoader->set("url", QString("loader-resource.txt"));
            int localCompletions = 0;
            localLoader->addEventListener("complete", [&localCompletions](const std::vector<double> &) {
                ++localCompletions;
                return 0.;
            });
            nsr::avmCall(localLoader->get("load"), {});
            check(localCompletions == 1 && nsr::avmString(localLoader->get("data")) == "offline fixture" &&
                      nsr::avmNumber(localLoader->get("bytesLoaded")) == 15. &&
                      nsr::avmNumber(localLoader->get("status")) == 200. &&
                      nsr::avmTruthy(localLoader->get("connected")),
                  "URLLoader local-file success path failed");
            nsr::avmCall(localLoader->get("close"), {});
            check(!nsr::avmTruthy(localLoader->get("connected")),
                  "URLLoader close state failed");
            netAbc.names[1] = "flash.display::Loader";
            nsr::Avm2Interpreter displayLoaderInterpreter(netAbc);
            auto displayLoader =
                std::get<nsr::AvmObjectPtr>(displayLoaderInterpreter.run(timerBody));
            auto loaderInfo = std::get<nsr::AvmObjectPtr>(displayLoader->get("contentLoaderInfo"));
            int loaderErrors = 0;
            loaderInfo->addEventListener("ioError", [&loaderErrors](const std::vector<double> &) {
                ++loaderErrors;
                return 0.;
            });
            nsr::avmCall(displayLoader->get("load"), {});
            check(loaderInfo && loaderErrors == 1 && displayLoader->contains("unloadAndStop") &&
                      loaderInfo->contains("applicationDomain") && loaderInfo->contains("url"),
                  "Loader offline compatibility path failed");
            nsr::Avm2Interpreter localDisplayLoaderInterpreter(netAbc);
            localDisplayLoaderInterpreter.setAssetRoot(libraryRoot.path());
            auto localDisplayLoader =
                std::get<nsr::AvmObjectPtr>(localDisplayLoaderInterpreter.run(timerBody));
            auto localInfo = std::get<nsr::AvmObjectPtr>(localDisplayLoader->get("contentLoaderInfo"));
            localDisplayLoader->set("url", QString("loader-resource.txt"));
            int loaderCompletions = 0;
            localInfo->addEventListener("complete", [&loaderCompletions](const std::vector<double> &) {
                ++loaderCompletions;
                return 0.;
            });
            nsr::avmCall(localDisplayLoader->get("load"), {});
            check(loaderCompletions == 1 && localInfo->contains("content") &&
                      nsr::avmNumber(localInfo->get("bytesLoaded")) == 15.,
                  "Loader local-file success path failed");
            QFile nestedResource(libraryRoot.path() + "/nested.swf");
            check(nestedResource.open(QIODevice::WriteOnly), "Cannot create nested SWF fixture");
            nestedResource.write(bytes(dir + "/nested-frame-action-demo.swf"));
            nestedResource.close();
            localDisplayLoader->set("url", QString("nested.swf"));
            nsr::avmCall(localDisplayLoader->get("load"), {});
            const auto nestedContent = std::get<nsr::AvmObjectPtr>(localInfo->get("content"));
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 1 && nestedContent &&
                      nsr::avmTruthy(nestedContent->get("nestedMovieReady")) &&
                      !nsr::avmString(nestedContent->get("sourceHash")).isEmpty(),
                  "Loader did not retain a validated nested Movie");
            bool nestedPointerEvent = false;
            nestedContent->addEventListener("mouseDown", [&nestedPointerEvent](const std::vector<double> &) {
                nestedPointerEvent = true;
                return 0.;
            });
            localDisplayLoaderInterpreter.dispatchPointerEvent("mouseDown", 2., 2.);
            check(nestedPointerEvent && nsr::avmString(nestedContent->get("sourceRoot")) ==
                                           libraryRoot.path(),
                  "Nested Loader content was not routed as an isolated display target");
            nestedContent->set("x", 4.);
            nestedContent->set("y", 6.);
            nestedContent->set("scaleX", .5);
            nestedContent->set("scaleY", .75);
            nestedContent->set("alpha", .5);
            nestedContent->set("depth", -4.);
            nestedContent->set("clipX", 2.);
            nestedContent->set("clipY", 3.);
            nestedContent->set("clipWidth", 20.);
            nestedContent->set("clipHeight", 18.);
            const auto nestedFrames = localDisplayLoaderInterpreter.nestedMovieFrames(0, {64, 64});
            check(nestedFrames.size() == 1 && nestedFrames.front().x == 4. &&
                      nestedFrames.front().y == 6. && nestedFrames.front().scaleX == .5 &&
                      nestedFrames.front().scaleY == .75 && nestedFrames.front().alpha == .5 &&
                      nestedFrames.front().depth == -4 &&
                      nestedFrames.front().clip.width() == 20.,
                  "Nested Loader placement and clipping state was not retained");
            QFile nestedAsset(libraryRoot.path() + "/nested-data.txt");
            check(nestedAsset.open(QIODevice::WriteOnly), "Cannot create nested asset fixture");
            nestedAsset.write("nested asset");
            nestedAsset.close();
            const auto nestedAssetResult = localDisplayLoaderInterpreter.resolveNestedAsset(
                0, "nested-data.txt");
            check(nestedAssetResult.ok && nestedAssetResult.data == QByteArray("nested asset"),
                  "Nested asset lookup did not use the retained Movie source root");
            bool nestedScopedEvent = false;
            nestedContent->addEventListener("childEvent", [&nestedScopedEvent](const std::vector<double> &) {
                nestedScopedEvent = true;
                return 0.;
            });
            check(localDisplayLoaderInterpreter.dispatchNestedEvent(0, "childEvent") == 1 &&
                      nestedScopedEvent,
                  "Nested child event scope did not dispatch to its retained target");
            bool nestedFrameEvent = false;
            nestedContent->addEventListener("enterFrame", [&nestedFrameEvent](const std::vector<double> &) {
                nestedFrameEvent = true;
                return 0.;
            });
            localDisplayLoaderInterpreter.advanceNestedTimelines(0);
            check(nestedFrameEvent, "Nested child timeline did not emit its first enterFrame event");
            check(localDisplayLoaderInterpreter.executeNestedFrameScripts(0, 0) &&
                      !localDisplayLoaderInterpreter.executeNestedFrameScripts(99, 0),
                  "Nested AVM1 frame-script scope did not remain bounded");
            const auto nestedProvenance = localDisplayLoaderInterpreter.nestedMovieProvenance(0);
            check(nestedProvenance.value("source").toString().endsWith("/nested.swf") &&
                      !nestedProvenance.value("sourceHash").toString().isEmpty() &&
                      nestedProvenance.value("abcCount").toInt() ==
                          nestedProvenance.value("runtimeCount").toInt(),
                  "Nested child provenance was not retained");
            const auto nestedState = localDisplayLoaderInterpreter.snapshot();
            nsr::avmCall(localDisplayLoader->get("unloadAndStop"), {});
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 0,
                  "Loader unload did not release nested Movie state");
            localDisplayLoaderInterpreter.restoreSnapshot(nestedState);
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 1,
                  "Nested Movie state was not restored");
            QFile nestedBranchResource(libraryRoot.path() + "/nested-branch.swf");
            check(nestedBranchResource.open(QIODevice::WriteOnly),
                  "Cannot create nested branch-end SWF fixture");
            nestedBranchResource.write(bytes(dir + "/nested-frame-branch-end-demo.swf"));
            nestedBranchResource.close();
            localDisplayLoader->set("url", QString("nested-branch.swf"));
            nsr::avmCall(localDisplayLoader->get("load"), {});
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 2 &&
                      localDisplayLoaderInterpreter.executeNestedFrameScripts(1, 0) &&
                      !localDisplayLoaderInterpreter.executeNestedFrameScripts(1, 1) &&
                      localDisplayLoaderInterpreter.executeNestedFrameScripts(1, 2),
                  "Nested AVM1 block-end, SWF 6 ActionIf, or shared stack behavior failed");
            QFile nestedPushResource(libraryRoot.path() + "/nested-push-swf3.swf");
            check(nestedPushResource.open(QIODevice::WriteOnly),
                  "Cannot create nested SWF 3 ActionPush fixture");
            nestedPushResource.write(bytes(dir + "/nested-frame-push-unavailable-swf3-demo.swf"));
            nestedPushResource.close();
            localDisplayLoader->set("url", QString("nested-push-swf3.swf"));
            nsr::avmCall(localDisplayLoader->get("load"), {});
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 3 &&
                      localDisplayLoaderInterpreter.executeNestedFrameScripts(2, 0),
                  "Nested SWF3 ActionPush was rejected despite Ruffle's version-agnostic decoder");
            netAbc.names[1] = "flash.net::LocalConnection";
            nsr::Avm2Interpreter connectionInterpreter(netAbc);
            auto connection = std::get<nsr::AvmObjectPtr>(connectionInterpreter.run(timerBody));
            auto mediaAbc = abc;
            mediaAbc.names.resize(2);
            for (const auto builtin : {QString("flash.media::Video"), QString("flash.net::NetStream"),
                                       QString("flash.net::URLStream"), QString("flash.events::StatusEvent")}) {
                mediaAbc.names[1] = builtin;
                nsr::Avm2Interpreter mediaInterpreter(mediaAbc);
                auto mediaObject = std::get<nsr::AvmObjectPtr>(mediaInterpreter.run(timerBody));
                check(mediaObject != nullptr, "Portable compatibility builtin construction failed");
            }
            mediaAbc.names[1] = "flash.media::Video";
            nsr::Avm2Interpreter videoInterpreter(mediaAbc);
            auto video = std::get<nsr::AvmObjectPtr>(videoInterpreter.run(timerBody));
            mediaAbc.names[1] = "flash.net::NetStream";
            nsr::Avm2Interpreter streamInterpreter(mediaAbc);
            auto stream = std::get<nsr::AvmObjectPtr>(streamInterpreter.run(timerBody));
            nsr::avmCall(video->get("attachNetStream"), {});
            nsr::avmCall(stream->get("play"), {1.});
            nsr::avmCall(stream->get("seek"), {12.5});
            check(nsr::avmTruthy(video->get("netStreamAttached")) &&
                      nsr::avmTruthy(stream->get("playing")) &&
                      nsr::avmNumber(stream->get("position")) == 12.5 &&
                      nsr::avmString(stream->get("statusCode")) == "NetStream.Play.Start",
                  "Portable Video/NetStream state APIs failed");
            nsr::avmCall(stream->get("pause"), {});
            nsr::avmCall(stream->get("close"), {});
            check(!nsr::avmTruthy(stream->get("playing")) && nsr::avmTruthy(stream->get("closed")),
                  "NetStream pause/close state failed");
            check(nsr::avmString(stream->get("statusCode")) == "NetStream.Play.Stop" &&
                      nsr::avmString(stream->get("statusLevel")) == "status",
                  "NetStream status transition failed");
            mediaAbc.names[1] = "flash.net::NetConnection";
            nsr::Avm2Interpreter netConnectionInterpreter(mediaAbc);
            auto netConnection = std::get<nsr::AvmObjectPtr>(netConnectionInterpreter.run(timerBody));
            nsr::avmCall(netConnection->get("connect"), {});
            check(nsr::avmTruthy(netConnection->get("connected")) && netConnection->contains("client"),
                  "NetConnection offline state failed");
            check(nsr::avmString(netConnection->get("statusCode")) ==
                      "NetConnection.Connect.Success",
                  "NetConnection success status failed");
            nsr::avmCall(netConnection->get("close"), {});
            check(!nsr::avmTruthy(netConnection->get("connected")),
                  "NetConnection close state failed");
            netConnection->set("uri", QString("https://offline.invalid/app"));
            nsr::avmCall(netConnection->get("connect"), {});
            check(!nsr::avmTruthy(netConnection->get("connected")) &&
                      nsr::avmString(netConnection->get("statusCode")) ==
                          "NetConnection.Connect.Failed",
                  "NetConnection remote failure status failed");
            mediaAbc.names[1] = "flash.net::URLStream";
            nsr::Avm2Interpreter urlStreamInterpreter(mediaAbc);
            urlStreamInterpreter.setAssetRoot(libraryRoot.path());
            auto urlStream = std::get<nsr::AvmObjectPtr>(urlStreamInterpreter.run(timerBody));
            int streamCompletions = 0;
            int streamErrors = 0;
            urlStream->addEventListener("complete", [&streamCompletions](const std::vector<double> &) {
                ++streamCompletions;
                return 0.;
            });
            urlStream->addEventListener("ioError", [&streamErrors](const std::vector<double> &) {
                ++streamErrors;
                return 0.;
            });
            urlStream->set("url", QString("loader-resource.txt"));
            nsr::avmCall(urlStream->get("load"), {});
            nsr::avmCall(urlStream->get("readUTFBytes"), {7.});
            check(streamCompletions == 1 && streamErrors == 0 && nsr::avmTruthy(urlStream->get("connected")) &&
                      nsr::avmNumber(urlStream->get("bytesTotal")) == 15. &&
                      nsr::avmString(urlStream->get("lastRead")) == "offline" &&
                      nsr::avmString(urlStream->get("statusCode")) == "URLStream.Load.Complete",
                  "URLStream local-resource state failed");
            urlStream->set("url", QString("https://offline.invalid/resource"));
            nsr::avmCall(urlStream->get("load"), {});
            check(streamErrors == 1 && !nsr::avmTruthy(urlStream->get("connected")) &&
                      nsr::avmString(urlStream->get("statusCode")) == "URLStream.Load.Failed",
                  "URLStream offline failure behavior failed");
            check(nsr::avmString(urlStream->get("error")).contains("internet-archive-availability"),
                  "URLStream archive candidates were not exposed on offline failure");
            mediaAbc.names[1] = "flash.events::StatusEvent";
            nsr::Avm2Interpreter statusInterpreter(mediaAbc);
            auto status = std::get<nsr::AvmObjectPtr>(statusInterpreter.run(timerBody));
            status->set("type", QString("status"));
            status->set("code", QString("NetConnection.Connect.Success"));
            status->set("level", QString("status"));
            check(nsr::avmString(status->get("code")) == "NetConnection.Connect.Success" &&
                      nsr::avmString(status->get("level")) == "status" &&
                      nsr::avmString(status->get("status")).isEmpty(),
                  "StatusEvent state properties failed");
            nsr::avmCall(connection->get("connect"), {});
            const auto client = connection->get("client");
            check(nsr::avmTruthy(connection->get("connected")) &&
                      std::get_if<nsr::AvmObjectPtr>(&client),
                  "LocalConnection compatibility failed");
            nsr::avmCall(connection->get("close"), {});
            check(!nsr::avmTruthy(connection->get("connected")),
                  "LocalConnection close failed");
            auto soundAbc = abc;
            soundAbc.names.resize(2);
            soundAbc.names[1] = "flash.media::Sound";
            nsr::Avm2Interpreter soundInterpreter(soundAbc);
            soundInterpreter.setSoundAssets({{7, 4}, {13, 2}});
            soundInterpreter.setSoundFormats({{7, QString("PCM LE")}, {13, QString("codec 1")} });
            nsr::Body soundBody;
            soundBody.locals = 1;
            soundBody.code = QByteArray::fromHex("644a010048");
            auto soundObject = std::get<nsr::AvmObjectPtr>(soundInterpreter.run(soundBody));
            auto secondSound = std::get<nsr::AvmObjectPtr>(soundInterpreter.run(soundBody));
            secondSound->set("assetId", 7.);
            nsr::avmCall(soundObject->get("play"), {});
            nsr::avmCall(secondSound->get("play"), {});
            const auto firstChannel = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            const auto secondChannel = std::get<nsr::AvmObjectPtr>(secondSound->get("channel"));
            check(firstChannel && secondChannel && firstChannel.get() != secondChannel.get(),
                  "Concurrent SoundChannel playback failed");
            const auto startEvents = soundInterpreter.takeSoundEvents();
            check(std::any_of(startEvents.cbegin(), startEvents.cend(), [](const nsr::SoundEvent &event) {
                      return event.action == "start" && event.assetId == 7;
                  }),
                  "Runtime sound start event was not queued");
            auto unsupportedSound = std::get<nsr::AvmObjectPtr>(soundInterpreter.run(soundBody));
            unsupportedSound->set("assetId", 13.);
            nsr::avmCall(unsupportedSound->get("play"), {});
            const auto unsupportedChannel =
                std::get<nsr::AvmObjectPtr>(unsupportedSound->get("channel"));
            check(unsupportedChannel && !nsr::avmTruthy(unsupportedChannel->get("assetLoaded")) &&
                      nsr::avmString(unsupportedSound->get("format")) == "codec 1",
                  "Unsupported sound codec was incorrectly marked playable");
            nsr::avmCall(soundObject->get("stop"), {});
            nsr::avmCall(secondSound->get("stop"), {});
            const auto stopEvents = soundInterpreter.takeSoundEvents();
            check(std::any_of(stopEvents.cbegin(), stopEvents.cend(), [](const nsr::SoundEvent &event) {
                      return event.action == "stop" && event.assetId == 7;
                  }),
                  "Runtime sound stop event was not queued");
            int soundEvents = 0;
            soundObject->addEventListener("soundComplete", [&soundEvents](const std::vector<double> &) {
                ++soundEvents;
                return 0.;
            });
            nsr::avmCall(soundObject->get("play"), {});
            soundInterpreter.advanceTimers(.05);
            auto activeChannel = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            check(soundEvents == 1 && activeChannel->contains("leftPeak") &&
                      activeChannel->contains("soundTransform"),
                  "Sound completion callback failed");
            nsr::avmCall(soundObject->get("play"), {0., 1.});
            soundInterpreter.advanceTimers(.05);
            check(soundEvents == 1, "Sound loop completed too early");
            soundInterpreter.advanceTimers(.05);
            check(soundEvents == 2, "Sound loop completion callback failed");
            nsr::avmCall(soundObject->get("play"), {});
            const auto soundState = soundInterpreter.snapshot();
            const auto soundChannelBefore = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            const auto soundPositionBefore = nsr::avmNumber(soundChannelBefore->get("position"));
            soundInterpreter.advanceTimers(.01);
            soundInterpreter.restoreSnapshot(soundState);
            const auto soundChannelAfter = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            check(soundChannelAfter && nsr::avmNumber(soundChannelAfter->get("position")) ==
                                      soundPositionBefore,
                  "Active SoundChannel state did not restore");
            nsr::avmCall(soundObject->get("stop"), {});
            soundInterpreter.advanceTimers(.1);
            check(soundEvents == 2 && nsr::avmTruthy(
                                      std::get<nsr::AvmObjectPtr>(soundObject->get("channel"))
                                          ->get("stopped")),
                  "Sound stop did not cancel the active channel");
            soundAbc.names[1] = "flash.media::SoundChannel";
            nsr::Avm2Interpreter channelInterpreter(soundAbc);
            auto channel = std::get<nsr::AvmObjectPtr>(channelInterpreter.run(soundBody));
            channelInterpreter.advanceTimers(.25);
            check(nsr::avmNumber(channel->get("position")) >= 250.,
                  "SoundChannel position did not advance");
            nsr::avmCall(channel->get("stop"), {});
            check(nsr::avmTruthy(channel->get("stopped")) && channel->contains("soundTransform"),
                  "SoundChannel builtin construction failed");
            nsr::avmCall(channel->get("setSoundTransform"), {0.5, -0.5});
            check(nsr::avmNumber(channel->get("leftPeak")) > nsr::avmNumber(channel->get("rightPeak")),
                  "SoundChannel peak transform failed");
            nsr::avmCall(soundObject->get("play"), {});
            auto stoppedChannel = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            nsr::avmCall(stoppedChannel->get("stop"), {});
            soundInterpreter.advanceTimers(.05);
            check(soundEvents == 2, "Stopped sound still delivered completion");
            auto displayAbc = abc;
            displayAbc.names.resize(4);
            displayAbc.names[1] = "flash.display::Sprite";
            displayAbc.names[2] = "flash.display::MovieClip";
            displayAbc.names[3] = "flash.display::Stage";
            nsr::Avm2Interpreter displayInterpreter(displayAbc);
            nsr::Body spriteBody;
            spriteBody.locals = 1;
            spriteBody.code = QByteArray::fromHex("644a010048");
            auto spriteObject = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(spriteBody));
            auto secondSprite = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(spriteBody));
            int focusedKeys = 0;
            int unfocusedKeys = 0;
            spriteObject->addEventListener("keyDown", [&focusedKeys](const std::vector<double> &) {
                ++focusedKeys;
                return 0.;
            });
            secondSprite->addEventListener("keyDown", [&unfocusedKeys](const std::vector<double> &) {
                ++unfocusedKeys;
                return 0.;
            });
            spriteObject->set("focused", true);
            secondSprite->set("focused", false);
            check(displayInterpreter.dispatchGlobalEvent("keyDown", {65.}) == 1 && focusedKeys == 1 &&
                      unfocusedKeys == 0,
                  "Keyboard input was not routed to the focused target");
            spriteObject->set("tabEnabled", true);
            secondSprite->set("tabEnabled", true);
            spriteObject->set("visible", true);
            secondSprite->set("visible", true);
            spriteObject->set("focused", true);
            secondSprite->set("focused", false);
            int focusIn = 0, focusOut = 0;
            secondSprite->addEventListener("focusIn", [&focusIn](const std::vector<double> &) {
                ++focusIn;
                return 0.;
            });
            spriteObject->addEventListener("focusOut", [&focusOut](const std::vector<double> &) {
                ++focusOut;
                return 0.;
            });
            check(displayInterpreter.focusNext() && !nsr::avmTruthy(spriteObject->get("focused")) &&
                      nsr::avmTruthy(secondSprite->get("focused")) && focusIn == 1 && focusOut == 1,
                  "Tab focus traversal did not transfer focus");
            check(displayInterpreter.focusNext(true) && nsr::avmTruthy(spriteObject->get("focused")) &&
                      !nsr::avmTruthy(secondSprite->get("focused")),
                  "Reverse tab focus traversal failed");
            check(spriteObject && spriteObject->contains("graphics") &&
                      spriteObject->contains("hitTestPoint") && spriteObject->contains("transform") &&
                      spriteObject->contains("filters") && spriteObject->contains("scale9Grid"),
                  "Sprite builtin construction failed");
            nsr::avmCall(spriteObject->get("applyFilters"), {2.});
            check(nsr::avmNumber(spriteObject->get("filterCount")) == 2.,
                  "DisplayObject filter state failed");
            spriteObject->set("cacheAsBitmap", true);
            auto cacheMatrix = std::make_shared<nsr::AvmObject>();
            cacheMatrix->set("a", 2.);
            spriteObject->set("cacheAsBitmapMatrix", cacheMatrix);
            const auto cachedSnapshot = spriteObject->snapshot();
            auto restoredSprite = std::make_shared<nsr::AvmObject>();
            restoredSprite->restoreSnapshot(cachedSnapshot);
            check(nsr::avmTruthy(restoredSprite->get("cacheAsBitmap")) &&
                      nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                          restoredSprite->get("cacheAsBitmapMatrix"))->get("a")) == 2.,
                  "DisplayObject cache metadata was not preserved in snapshots");
            spriteObject->set("width", 20.);
            spriteObject->set("height", 10.);
            spriteObject->set("x", 10.);
            spriteObject->set("scaleX", 2.);
            nsr::avmCall(spriteObject->get("localToGlobal"), {3., 4.});
            check(nsr::avmNumber(spriteObject->get("lastGlobalX")) == 16.,
                  "DisplayObject localToGlobal failed");
            nsr::avmCall(spriteObject->get("requestFocus"), {});
            check(nsr::avmTruthy(spriteObject->get("focused")), "DisplayObject focus failed");
            check(nsr::avmNumber(nsr::avmCall(spriteObject->get("hitTestPoint"), {15., 5.})) == 1. &&
                      nsr::avmNumber(nsr::avmCall(spriteObject->get("hitTestPoint"), {55., 5.})) == 0.,
                  "Sprite hit testing failed");
            int pointerEvents = 0;
            spriteObject->addEventListener("mouseDown", [&pointerEvents](const std::vector<double> &) {
                ++pointerEvents;
                return 0.;
            });
            check(displayInterpreter.dispatchPointerEvent("mouseDown", 15., 5., {15., 5., 1.}) == 1 &&
                      pointerEvents == 1,
                  "Display-tree pointer targeting failed");
            spriteObject->set("visible", false);
            check(displayInterpreter.dispatchPointerEvent("mouseDown", 15., 5., {15., 5., 1.}) == 0,
                  "Invisible display object received pointer input");
            spriteObject->set("visible", true);
            spriteObject->set("mouseEnabled", false);
            check(displayInterpreter.dispatchPointerEvent("mouseDown", 15., 5., {15., 5., 1.}) == 0,
                  "Mouse-disabled display object received pointer input");
            spriteObject->set("mouseEnabled", true);
            spriteObject->set("rotation", 90.);
            nsr::avmCall(spriteObject->get("localToGlobal"), {1., 0.});
            check(std::abs(nsr::avmNumber(spriteObject->get("lastGlobalX")) - 10.) < 1e-6 &&
                      std::abs(nsr::avmNumber(spriteObject->get("lastGlobalY")) - 2.) < 1e-6,
                  "DisplayObject rotation transform failed");
            auto graphics = std::get<nsr::AvmObjectPtr>(spriteObject->get("graphics"));
            nsr::avmCall(graphics->get("drawRect"), {0., 0., 20., 10.});
            check(nsr::avmNumber(graphics->get("commandCount")) == 1. &&
                      nsr::avmString(graphics->get("lastCommand")) == "drawRect",
                  "Graphics command state failed");
            nsr::avmCall(spriteObject->get("startDrag"), {});
            check(nsr::avmTruthy(spriteObject->get("dragging")), "Sprite startDrag failed");
            nsr::avmCall(spriteObject->get("stopDrag"), {});
            check(!nsr::avmTruthy(spriteObject->get("dragging")), "Sprite stopDrag failed");
            nsr::Body movieClipBody = spriteBody;
            movieClipBody.code = QByteArray::fromHex("644a020048");
            auto movieClip = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(movieClipBody));
            check(movieClip && nsr::avmTruthy(movieClip->get("playing")) &&
                      nsr::avmNumber(movieClip->get("currentFrame")) == 1.,
                  "MovieClip builtin construction failed");
            nsr::avmCall(movieClip->get("gotoAndStop"), {4.});
            check(!nsr::avmTruthy(movieClip->get("playing")) &&
                      nsr::avmNumber(movieClip->get("currentFrame")) == 4. &&
                      !displayInterpreter.takeFrameRequest(),
                  "MovieClip gotoAndStop behavior failed");
            movieClip->set("totalFrames", 5.);
            nsr::avmCall(movieClip->get("gotoAndPlay"), {2.});
            check(nsr::avmTruthy(movieClip->get("playing")) &&
                      nsr::avmNumber(movieClip->get("currentFrame")) == 2. &&
                      !displayInterpreter.takeFrameRequest(),
                  "MovieClip gotoAndPlay behavior failed");
            nsr::avmCall(movieClip->get("nextFrame"), {});
            nsr::avmCall(movieClip->get("nextFrame"), {});
            nsr::avmCall(movieClip->get("prevFrame"), {});
            check(nsr::avmNumber(movieClip->get("currentFrame")) == 3.,
                  "MovieClip nextFrame or prevFrame behavior failed");
            nsr::Body stageBody = spriteBody;
            stageBody.code = QByteArray::fromHex("644a030048");
            auto stage = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(stageBody));
            check(stage && stage->contains("graphics") && stage->contains("invalidate") &&
                      nsr::avmNumber(stage->get("stageWidth")) == 650.,
                  "Stage builtin construction failed");
            auto vectorAbc = abc;
            vectorAbc.names.resize(6);
            vectorAbc.names[1] = "__AS3__.vec::Vector.<int>";
            vectorAbc.names[2] = "push";
            vectorAbc.names[3] = "insertAt";
            vectorAbc.names[4] = "removeAt";
            vectorAbc.names[5] = "length";
            nsr::Body vectorCtor;
            vectorCtor.locals = 1;
            vectorCtor.maxStack = 4;
            vectorCtor.code = QByteArray::fromHex("6424024a010148");
            nsr::Avm2Interpreter vectorInterpreter(vectorAbc);
            auto vectorValue = vectorInterpreter.run(vectorCtor);
            auto vector = std::get<nsr::AvmObjectPtr>(vectorValue);
            check(vector && vector->contains("__vector") &&
                      nsr::avmString(vector->get("__vectorType")) == "int" &&
                      nsr::avmNumber(vector->get("length")) == 2.,
                  "Typed Vector construction failed");
            nsr::Body vectorOps = vectorCtor;
            vectorOps.code = QByteArray::fromHex("6424024a01012a240946020148");
            check(nsr::avmNumber(vectorInterpreter.run(vectorOps)) == 3.,
                  "Vector push failed");
            nsr::Body vectorInsert = vectorCtor;
            vectorInsert.code = QByteArray::fromHex("6424024a01012a2400240746030229660548");
            check(nsr::avmNumber(vectorInterpreter.run(vectorInsert)) == 3.,
                  "Vector insertAt failed");
            nsr::Body nestedVector = vectorCtor;
            vectorAbc.names[1] = "__AS3__.vec::Vector.<Vector.<int>>";
            check(nsr::avmString(std::get<nsr::AvmObjectPtr>(vectorInterpreter.run(nestedVector))
                                     ->get("__vectorType")) == "Vector.<int>",
                  "Multidimensional Vector type was not preserved");
            nsr::Body badVector = vectorCtor;
            badVector.code = QByteArray::fromHex("6424014a0101240146040148");
            bool vectorBounds = false;
            try {
                vectorInterpreter.run(badVector);
            } catch (...) {
                vectorBounds = true;
            }
            check(vectorBounds, "Vector removeAt accepted an out-of-range index");
        }
        for (int run = 0; run < 3; ++run) {
            nsr::NativeCompiler jit;
            auto result = jit.compile({abc});
            check(result.compiled == 2 && result.rejected == 0, "Expected native compilation");
            check(jit.invoke(0, 1, {18.5}) == 42., "Native result mismatch");
            check(jit.invoke(0, 1, {-4}) == -3., "Native negative result mismatch");
            bool bad = false;
            try {
                jit.invoke(0, 1, {});
            } catch (...) {
                bad = true;
            }
            check(bad, "Invalid native invocation accepted");
        }
        {
            auto optional = abc;
            optional.methods[1].flags = 0x08; // HAS_OPTIONAL
            optional.methods[1].optional = {{0, 0}};
            nsr::NativeCompiler jit;
            const auto result = jit.compile({optional});
            const auto omitted = jit.invoke(0, 1, {});
            const auto supplied = jit.invoke(0, 1, {18.5});
            check(result.rejected == 0 && result.compiled == 2 && omitted == 5. &&
                      supplied == 42.,
                  "Optional numeric parameter lowering failed");
            bool excess = false;
            try {
                jit.invoke(0, 1, {1., 2.});
            } catch (...) {
                excess = true;
            }
            check(excess, "Optional numeric parameter accepted excess arguments");
        }
        for (const auto flag : {uint8_t(0x01), uint8_t(0x04)}) {
            auto variadic = abc;
            variadic.methods[1].flags = flag;
            nsr::NativeCompiler jit;
            const auto result = jit.compile({variadic});
            check(result.rejected == 0 && jit.invoke(0, 1, {18.5, 99.}) == 42.,
                  "Arguments/rest numeric method lowering failed");
            bool missing = false;
            try {
                jit.invoke(0, 1, {});
            } catch (...) {
                missing = true;
            }
            check(missing, "Arguments/rest method accepted missing required parameter");
        }
        {
            auto handled = abc;
            handled.bodies[1].exceptions = 1;
            handled.bodies[1].handlers = {{0, uint32_t(handled.bodies[1].code.size()),
                                           uint32_t(handled.bodies[1].code.size()), 0, 0}};
            nsr::NativeCompiler jit;
            const auto result = jit.compile({handled});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "Non-throwing numeric exception metadata was rejected");
        }
        {
            auto objectException = abc;
            objectException.names.push_back("Object");
            const auto objectType = uint32_t(objectException.names.size() - 1);
            objectException.methods[1].result = objectType;
            objectException.methods[1].params = {objectType};
            objectException.bodies[1].locals = 2;
            objectException.bodies[1].code = QByteArray::fromHex("d148");
            objectException.bodies[1].exceptions = 1;
            objectException.bodies[1].handlers = {{0, 2, 2, 0, 0}};
            auto value = std::make_shared<nsr::AvmObject>();
            nsr::NativeCompiler jit;
            const auto result = jit.compile({objectException});
            const auto returned = jit.invokeValue(0, 1, {value});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      std::get<nsr::AvmObjectPtr>(returned) == value,
                  "Object AVM2 method with exception metadata was rejected");
        }
        {
            auto catchScope = abc;
            catchScope.bodies[1].code = QByteArray::fromHex("5a0048");
            catchScope.bodies[1].exceptions = 1;
            catchScope.bodies[1].handlers = {{0, 3, 3, 0, 0}};
            nsr::Avm2Interpreter interpreter(catchScope);
            const auto value = interpreter.run(catchScope.bodies[1], {18.5});
            const auto object = std::get_if<nsr::AvmObjectPtr>(&value);
            check(object && *object && nsr::avmNumber((*object)->get("target")) == 3.,
                  "newcatch did not materialize bounded catch scope");
        }
        {
            auto thrown = abc;
            thrown.bodies[1].code = QByteArray::fromHex("24020329242a48");
            thrown.bodies[1].exceptions = 1;
            thrown.bodies[1].handlers = {{0, 3, 3, 0, 0}};
            nsr::NativeCompiler jit;
            const auto result = jit.compile({thrown});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "Numeric exception handler fallback failed");
        }
        {
            auto activation = abc;
            activation.methods[1].flags = 0x02; // NEED_ACTIVATION
            nsr::NativeCompiler jit;
            const auto result = jit.compile({activation});
            check(result.rejected == 0 && result.compiled == 2 && result.interpreted == 0 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "NEED_ACTIVATION incorrectly blocked an ordinary method call");
        }
        {
            auto defaultLocal = abc;
            defaultLocal.methods[1].params.clear();
            defaultLocal.bodies[1].locals = 2;
            defaultLocal.bodies[1].code = QByteArray::fromHex("d148");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({defaultLocal});
            check(result.rejected == 0 && jit.invoke(0, 1, {}) == 0.,
                  "Numeric default local was not initialized");
        }
        {
            auto typedFallback = abc;
            typedFallback.names.push_back("Object");
            const auto objectType = uint32_t(typedFallback.names.size() - 1);
            typedFallback.methods[1].result = objectType;
            typedFallback.methods[1].params = {objectType};
            typedFallback.bodies[1].locals = 2;
            typedFallback.bodies[1].code = QByteArray::fromHex("d148");
            auto object = std::make_shared<nsr::AvmObject>();
            nsr::NativeCompiler jit;
            const auto result = jit.compile({typedFallback});
            const auto returned = jit.invokeValue(0, 1, {object});
            check(result.interpreted >= 1 && result.rejected == 0 &&
                      std::get<nsr::AvmObjectPtr>(returned) == object,
                  "Object-typed AVM2 method did not use the interpreter fallback");
            auto voidFallback = typedFallback;
            voidFallback.methods[1].result = 0;
            voidFallback.methods[1].params.clear();
            voidFallback.bodies[1].locals = 1;
            voidFallback.bodies[1].code = QByteArray::fromHex("47");
            nsr::NativeCompiler voidJit;
            const auto voidResult = voidJit.compile({voidFallback});
            check(voidResult.interpreted == 1 && voidResult.rejected == 0 &&
                      std::holds_alternative<std::monostate>(voidJit.invokeValue(0, 1)),
                  "Void AVM2 method did not use the interpreter fallback");
        }
        {
            auto callVoid = abc;
            callVoid.names.resize(2);
            callVoid.names[1] = "mark";
            callVoid.bodies[1].locals = 3;
            callVoid.bodies[1].code = QByteArray::fromHex("d1d24f010147");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({callVoid});
            check(result.interpreted >= 1 && result.rejected == 0,
                  "callpropvoid method did not use the interpreter fallback");
        }
        auto comparisons = abc;
        comparisons.bodies[1].code = QByteArray::fromHex("d12405a42402ab48");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({comparisons});
            check(result.compiled == 2 && jit.invoke(0, 1, {18.5}) == 0.,
                  "Numeric modulo/comparison lowering failed");
        }
        {
            auto logicalNot = abc;
            logicalNot.bodies[1].code = QByteArray::fromHex("24009648");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({logicalNot});
            check(result.interpreted == 1 && result.rejected == 0 &&
                      jit.invoke(0, 1) == 1.,
                  "AVM2 not opcode did not use the interpreter fallback");
        }
        auto branched = abc;
        branched.bodies[1].code = QByteArray::fromHex("242a1000000048");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({branched});
            check(result.interpreted == 1 && jit.invoke(0, 1, {18.5}) == 42.,
                  "Numeric branch interpreter failed");
        }
        {
            auto comparedBranch = abc;
            // pushbyte 1; pushbyte 1; ifeq (zero offset); pushbyte 42; return.
            comparedBranch.bodies[1].code = QByteArray::fromHex("2401240113000000242a48");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({comparedBranch});
            check(result.interpreted == 1 && result.rejected == 0 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "AVM2 ifeq interpreter fallback failed");
        }
        {
            nsr::Body conditional;
            conditional.locals = 1;
            conditional.maxStack = 1;
            conditional.code = QByteArray::fromHex("2611000000242a48");
            nsr::Avm2Interpreter interpreter(abc);
            check(nsr::avmNumber(interpreter.run(conditional)) == 42.,
                  "AVM2 iftrue interpreter fallback failed");
        }
        {
            auto switched = abc;
            // pushbyte 0; lookupswitch (default -> 0, case 0 -> 42).
            switched.bodies[1].code.clear();
            for (const auto byte : {0x24, 0x00, 0x1b, 0x0b, 0x00, 0x00, 0x00,
                                    0x08, 0x00, 0x00, 0x24, 0x2a, 0x48, 0x24, 0x00, 0x48})
                switched.bodies[1].code.append(char(byte));
            nsr::Avm2Interpreter interpreter(switched);
            check(nsr::avmNumber(interpreter.run(switched.bodies[1])) == 42.,
                  "AVM2 lookupswitch control flow failed");
            switched.bodies[1].code[1] = char(1);
            check(nsr::avmNumber(interpreter.run(switched.bodies[1])) == 0.,
                  "AVM2 lookupswitch default branch failed");
            switched.bodies[1].code = QByteArray::fromHex("24001b000000ffffffff03");
            bool truncatedSwitchRejected = false;
            try {
                interpreter.run(switched.bodies[1]);
            } catch (const std::exception &error) {
                truncatedSwitchRejected = QString::fromUtf8(error.what()).contains("lookupswitch table");
            }
            check(truncatedSwitchRejected, "Oversized AVM2 lookupswitch table was not bounded");
        }
        auto scoped = abc;
        scoped.bodies[1].code.prepend(QByteArray::fromHex("d030"));
        scoped.bodies[1].maxScope = 1;
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({scoped});
            check(result.compiled == 2 && jit.invoke(0, 1, {18.5}) == 42.,
                  "Receiver scope numeric method failed");
        }
        auto unsupported = abc;
        unsupported.bodies[1].code = QByteArray::fromHex("ff48");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({unsupported});
            check(result.rejected == 1 && !jit.contains(0, 1), "Unsupported opcode was compiled");
        }
        // 0x99 is not assigned a standard AVM2 stack contract. Keep it
        // explicitly rejected until a producer/specification establishes its
        // operands and result semantics; treating it as an arithmetic alias
        // would silently corrupt game logic.
        auto reservedOpcode = abc;
        reservedOpcode.bodies[1].code = QByteArray::fromHex("242a24019948");
        bool reservedRejected = false;
        try {
            nsr::Avm2Interpreter reservedInterpreter(reservedOpcode);
            reservedInterpreter.run(reservedOpcode.bodies[1]);
        } catch (const std::exception &error) {
            reservedRejected = QString::fromUtf8(error.what()).contains("0x99");
        }
        check(reservedRejected, "Reserved AVM2 opcode 0x99 lost its explicit diagnostic");
        auto producerReserved = abc;
        producerReserved.bodies[1].code = QByteArray::fromHex("8b48");
        bool producerReservedRejected = false;
        try {
            nsr::Avm2Interpreter producerInterpreter(producerReserved);
            producerInterpreter.run(producerReserved.bodies[1]);
        } catch (const std::exception &error) {
            producerReservedRejected = QString::fromUtf8(error.what()).contains("0x8b");
        }
        check(producerReservedRejected,
              "Producer-specific AVM2 opcode 0x8b lost its explicit diagnostic");
        auto nullLiteral = abc;
        nullLiteral.bodies[1].code = QByteArray::fromHex("2029242a48");
        {
            nsr::NativeCompiler jit;
            const auto result = jit.compile({nullLiteral});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      nsr::avmNumber(jit.invokeValue(0, 1, {})) == 42.,
                  "Interpreter fallback did not retain AVM2 null literal semantics");
        }
        auto undefinedLiteral = abc;
        undefinedLiteral.bodies[1].code = QByteArray::fromHex("2129242a48");
        {
            nsr::NativeCompiler jit;
            const auto result = jit.compile({undefinedLiteral});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      nsr::avmNumber(jit.invokeValue(0, 1, {})) == 42.,
                  "Interpreter fallback did not retain AVM2 undefined literal semantics");
        }
        {
            auto dispatchObject = std::make_shared<nsr::AvmObject>();
            dispatchObject->set("method0", nsr::AvmFunction([](const std::vector<double> &) {
                return 123.;
            }));
            nsr::Body interfaceCall;
            interfaceCall.locals = 2;
            interfaceCall.code = QByteArray::fromHex("d124004d000148");
            nsr::Avm2Interpreter dispatchInterpreter(abc);
            check(nsr::avmNumber(dispatchInterpreter.run(interfaceCall,
                                                          {nsr::AvmValue(dispatchObject)})) == 123.,
                  "AVM2 callinterface method-slot dispatch failed");
        }
        const std::vector<QByteArray> interpreterCoverage = {
            QByteArray::fromHex("240329"),       // throw
            QByteArray::fromHex("060029242a48"), // dxns
            QByteArray::fromHex("080029242a48"), // kill
            QByteArray::fromHex("240007242a48"), // dxnslate
            QByteArray::fromHex("0a29242a48"),   // lf32x4 fallback
            QByteArray::fromHex("240124020b242a48"), // sf32x4
            QByteArray::fromHex("240124021e29242a48"), // nextname
            QByteArray::fromHex("24003829242a48"), // lf32 fallback
            QByteArray::fromHex("24003929242a48"), // lf64 fallback
            QByteArray::fromHex("2c0029242a48"), // pushstring
            QByteArray::fromHex("2329242a48"),   // nextvalue
            QByteArray::fromHex("330029242a48"), // pushdecimal
            QByteArray::fromHex("3d29242a48"),   // sf32 fallback
            QByteArray::fromHex("240124023a29242a48"), // si8
            QByteArray::fromHex("5e0029242a48"), // findproperty
            QByteArray::fromHex("24012402a529242a48"), // lshift/bitwise family
            QByteArray::fromHex("24012402a82948"), // bitand, then return
            QByteArray::fromHex("2712000000242a48"), // iffalse
            QByteArray::fromHex("2401240214000000242a48"), // ifge
            QByteArray::fromHex("9201242a48"), // inclocal
            QByteArray::fromHex("eb00242a48"), // producer declocal_i
            QByteArray::fromHex("ed00242a48"), // wide producer declocal
            QByteArray::fromHex("24008a48"), // checkfilter compatibility marker
            QByteArray::fromHex("24022403c548"), // extended add_i
            QByteArray::fromHex("20440100"), // callstatic dispatch path
            QByteArray::fromHex("20430000"), // callmethod dispatch path
            QByteArray::fromHex("5f0029242a48"), // finddef lookup path
            QByteArray::fromHex("5c0029242a48"), // findpropglobal lookup path
            QByteArray::fromHex("20590048"), // getdescendants fallback
            QByteArray::fromHex("5a0048"), // newcatch scope fallback
            QByteArray::fromHex("2400ef00000048"), // debug metadata no-op
            QByteArray::fromHex("24007948"), // convert_f
            QByteArray::fromHex("24007a48"), // unplus
            QByteArray::fromHex("24007b48"), // convert_f4 fallback
            QByteArray::fromHex("540048"), // pushfloat4 fallback
            QByteArray::fromHex("f00048"), // debugline metadata
            QByteArray::fromHex("f10048"), // debugfile metadata
            QByteArray::fromHex("f20048"), // bkptline metadata
            QByteArray::fromHex("f348"), // timestamp metadata marker
            QByteArray::fromHex("24000148"), // bkpt without an operand
            QByteArray::fromHex("24008f0048"), // negate_p number-context fallback
            QByteArray::fromHex("24012402b50048"), // add_p
            QByteArray::fromHex("24012402b60048"), // subtract_p
            QByteArray::fromHex("24012402b70048"), // multiply_p
            QByteArray::fromHex("24012402b80048"), // divide_p
            QByteArray::fromHex("24012402b90048"), // modulo_p
            QByteArray::fromHex("9401d148"), // standard declocal
            QByteArray::fromHex("242a9548"), // typeof
            QByteArray::fromHex("204b0000"), // callsuperid dispatch path
            QByteArray::fromHex("204d0000"), // callinterface dispatch path
            QByteArray::fromHex("20530048"), // applytype with no parameters
            QByteArray::fromHex("2401e048"), // esc_xelem
            QByteArray::fromHex("2401e148"), // esc_xattr
            QByteArray::fromHex("24015048"), // sxi1
            QByteArray::fromHex("24ff5148"), // sxi8
            QByteArray::fromHex("24ff5248"), // sxi16
            QByteArray::fromHex("310048"), // pushnamespace
            QByteArray::fromHex("3448"), // pushdnan
            QByteArray::fromHex("24013648"), // li16
            QByteArray::fromHex("24013748"), // li32
            QByteArray::fromHex("240124013c48"), // si32
            QByteArray::fromHex("240124023e242a48"), // sf64 fallback
            QByteArray::fromHex("20b20048"), // istype with null value
            QByteArray::fromHex("20e80048"), // wide istype
            QByteArray::fromHex("2020b148"), // instanceof
            QByteArray::fromHex("24012402a7242a48"), // urshift
            QByteArray::fromHex("24012402ad48"), // less than
            QByteArray::fromHex("24012402ae48"), // less than or equal
            QByteArray::fromHex("24012402af48"), // greater than
            QByteArray::fromHex("24012402b048"), // greater than or equal
            QByteArray::fromHex("d0f52947") // verifypass compatibility marker
        };
        for (size_t coverageIndex = 0; coverageIndex < interpreterCoverage.size(); ++coverageIndex) {
            const auto &code = interpreterCoverage[coverageIndex];
            auto bodyCoverage = abc;
            bodyCoverage.bodies[1].code = code;
            nsr::NativeCompiler jit;
            const auto result = jit.compile({bodyCoverage});
            if (!(result.rejected == 0 && jit.contains(0, 1)))
                throw std::runtime_error("AVM2 interpreter coverage case was still rejected: " +
                                         std::to_string(coverageIndex));
        }
        {
            nsr::Body breakpoint;
            breakpoint.locals = 1;
            breakpoint.code = QByteArray::fromHex("24000148");
            nsr::Avm2Interpreter interpreter(abc);
            check(nsr::avmNumber(interpreter.run(breakpoint, {})) == 0.,
                  "AVM2 bkpt incorrectly consumed a following operand");
        }
        {
            auto inObject = std::make_shared<nsr::AvmObject>();
            inObject->setDictionaryValue(nsr::AvmValue(0.), 1.);
            nsr::Body inBody;
            inBody.locals = 1;
            // This runtime's bounded in path consumes the property name then
            // the object, matching the established fallback stack contract.
            inBody.code = QByteArray::fromHex("2400d0b448");
            nsr::Avm2Interpreter inInterpreter(abc);
            check(nsr::avmTruthy(inInterpreter.run(inBody, {}, inObject)),
                  "AVM2 in opcode 0xb4 did not find an object property");
            inBody.code = QByteArray::fromHex("2400d0ea48");
            check(nsr::avmTruthy(inInterpreter.run(inBody, {}, inObject)),
                  "AVM2 wide in opcode 0xea did not find an object property");
        }
        {
            nsr::Avm2Interpreter typeInterpreter(abc);
            bool typeChecksReturnedFalse = true;
            for (const auto opcode : {uint8_t(0xb1), uint8_t(0xb3), uint8_t(0xe9)}) {
                nsr::Body typeBody;
                typeBody.locals = 1;
                typeBody.code = QByteArray::fromHex("2020") + QByteArray(1, char(opcode)) +
                                QByteArray::fromHex("48");
                const auto result = typeInterpreter.run(typeBody, {});
                const auto booleanResult = std::get_if<bool>(&result);
                typeChecksReturnedFalse = typeChecksReturnedFalse && booleanResult &&
                                          !*booleanResult;
            }
            check(typeChecksReturnedFalse,
                  "AVM2 instance/type binary operations changed null handling");
            for (const auto opcode : {uint8_t(0xb2), uint8_t(0xe8)}) {
                nsr::Body isTypeBody;
                isTypeBody.locals = 1;
                isTypeBody.code = QByteArray::fromHex("20") + QByteArray(1, char(opcode)) +
                                  QByteArray::fromHex("0048");
                const auto result = typeInterpreter.run(isTypeBody, {});
                const auto booleanResult = std::get_if<bool>(&result);
                typeChecksReturnedFalse = typeChecksReturnedFalse && booleanResult &&
                                          !*booleanResult;
            }
            check(typeChecksReturnedFalse,
                  "AVM2 istype immediate lowering changed null handling");
            nsr::Body asTypeLateBody;
            asTypeLateBody.locals = 1;
            asTypeLateBody.code = QByteArray::fromHex("20208748");
            check(std::holds_alternative<std::nullptr_t>(
                      typeInterpreter.run(asTypeLateBody, {})),
                  "AVM2 astypelate changed undefined-type handling");
        }
        auto underflow = abc;
        underflow.bodies[1].code = QByteArray::fromHex("a048");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({underflow});
            check(result.rejected == 1, "Stack underflow was compiled");
        }
        for (int n = 0; n < bytes(dir + "/numeric.abc").size(); ++n) {
            bool bad = false;
            try {
                nsr::Abc::parse(bytes(dir + "/numeric.abc").left(n), "bad");
            } catch (...) {
                bad = true;
            }
            check(bad, "Truncated ABC accepted");
        }
        nsr::AvmSession s;
        {
            nsr::AvmSession metricsSession;
            metricsSession.open(dir + "/avm1-arithmetic-demo.swf", false);
            metricsSession.setExecutionMetricsEnabled(true);
            check(metricsSession.executeActionRecords({nsr::ActionRecord{0x01, {}}}) &&
                      metricsSession.metrics.avm1ActionDispatches == 1,
                  "Opt-in AVM1 dispatch metrics did not count a validated action record");
            metricsSession.resume();
            metricsSession.advance(.25);
            check(metricsSession.metrics.simulationTicks > 0,
                  "Opt-in simulation metrics did not count advanced timeline ticks");
        }
        {
            QTemporaryDir artifactDir;
            check(artifactDir.isValid(), "Artifact test directory unavailable");
            nsr::GameArtifactManager artifacts(artifactDir.path());
            const auto artifact = artifacts.ensure(dir + "/square-C.swf",
                                                    QCoreApplication::applicationFilePath());
            check(!artifact.isEmpty() && artifacts.inspect(dir + "/square-C.swf").current,
                  "Compiled worker artifact was not manifest-validated");
            for (const auto &profile : {QStringLiteral("swf1.json"),
                                        QStringLiteral("swf2.json"),
                                        QStringLiteral("swf3.json"),
                                        QStringLiteral("swf4.json"),
                                        QStringLiteral("swf5.json"),
                                        QStringLiteral("swf6.json"),
                                        QStringLiteral("swf7.json")}) {
                QFile sourceProfile(QDir(QCoreApplication::applicationDirPath())
                                        .filePath("schemas/avm1/" + profile));
                QFile copiedProfile(QDir(QFileInfo(artifact).absolutePath())
                                        .filePath("schemas/avm1/" + profile));
                check(sourceProfile.open(QIODevice::ReadOnly) &&
                          copiedProfile.open(QIODevice::ReadOnly) &&
                          sourceProfile.readAll() == copiedProfile.readAll(),
                      "Worker artifact did not receive an AVM1 schema profile");
            }
            nsr::CompileResult compilationManifest;
            compilationManifest.compiled = 3;
            compilationManifest.interpreted = 1;
            artifacts.recordCompilation(dir + "/square-C.swf", compilationManifest);
            check(artifacts.inspect(dir + "/square-C.swf").codeCurrent,
                  "SWF-specific compilation manifest was not source/ABI validated");
            const auto codeMovie = nsr::Movie::load(dir + "/avm2-demo.swf");
            artifacts.recordCompilation(dir + "/avm2-demo.swf", compilationManifest,
                                        codeMovie->abc);
            QFile codeFile(artifacts.codeManifestPath(dir + "/avm2-demo.swf"));
            check(codeFile.open(QIODevice::ReadOnly), "Compilation manifest was not written");
            const auto codeObject = QJsonDocument::fromJson(codeFile.readAll()).object();
            check(codeObject.value("methods").toArray().size() == int(codeMovie->abc.front().bodies.size()) &&
                      !codeObject.value("methods").toArray().at(0).toObject()["code"].toString().isEmpty(),
                  "Compilation manifest did not retain SWF method bytecode");
            check(!artifacts.readCompilationPlan(dir + "/avm2-demo.swf").isEmpty(),
                  "Validated compilation plan could not be loaded");
            // AvmSession startup consumes the validated serialized method bodies
            // while Movie::load still supplies the original SWF assets.
            nsr::GameArtifactManager defaultArtifacts;
            defaultArtifacts.recordCompilation(dir + "/avm2-demo.swf", compilationManifest,
                                               codeMovie->abc);
            nsr::AvmSession persistedSession;
            persistedSession.open(dir + "/avm2-demo.swf");
            check(persistedSession.compilationPlanLoaded && persistedSession.movie &&
                      !persistedSession.movie->assets.empty(),
                  "AvmSession did not reload validated code while retaining SWF assets");
            auto bytecodeTampered = codeObject;
            auto methodArray = bytecodeTampered.value("methods").toArray();
            auto methodObject = methodArray.at(0).toObject();
            methodObject["code"] = QStringLiteral("AA==");
            methodArray[0] = methodObject;
            bytecodeTampered["methods"] = methodArray;
            QFile bytecodeFile(artifacts.codeManifestPath(dir + "/avm2-demo.swf"));
            check(bytecodeFile.open(QIODevice::WriteOnly | QIODevice::Truncate),
                  "Could not tamper serialized method plan");
            const auto bytecodeData = QJsonDocument(bytecodeTampered).toJson(QJsonDocument::Compact);
            bytecodeFile.write(bytecodeData);
            bytecodeFile.close();
            check(artifacts.readCompilationPlan(dir + "/avm2-demo.swf").isEmpty(),
                  "Tampered serialized method bytecode was accepted");
            artifacts.recordCompilation(dir + "/avm2-demo.swf", compilationManifest,
                                        codeMovie->abc);
            QTemporaryDir besideDir;
            check(besideDir.isValid(), "Runnable sidecar directory unavailable");
            const auto besideSwf = besideDir.path() + "/movie.swf";
            const auto besideManifest = besideDir.path() + "/movie.nsr-run";
            check(QFile::copy(dir + "/square-C.swf", besideSwf),
                  "Could not create runnable sidecar SWF");
            nsr::RunnableManifest sidecar;
            sidecar.swfPath = "movie.swf";
            sidecar.swfSha256 = QCryptographicHash::hash(bytes(dir + "/square-C.swf"),
                                                         QCryptographicHash::Sha256);
            sidecar.target = QSysInfo::buildAbi();
            sidecar.compiler = "test";
            sidecar.write(besideManifest);
            const auto loadedSidecar = nsr::RunnableManifest::read(besideManifest);
            check(loadedSidecar.resolveSwf(besideManifest) == besideSwf,
                  "Runnable manifest did not resolve its sidecar original SWF");
            auto tampered = codeObject;
            tampered["sha256"] = QString(64, '0');
            QFile tamperedFile(artifacts.codeManifestPath(dir + "/avm2-demo.swf"));
            check(tamperedFile.open(QIODevice::WriteOnly | QIODevice::Truncate),
                  "Could not tamper compilation manifest");
            const auto tamperedData = QJsonDocument(tampered).toJson(QJsonDocument::Compact);
            tamperedFile.write(tamperedData);
            tamperedFile.close();
            check(artifacts.readCompilationPlan(dir + "/avm2-demo.swf").isEmpty(),
                  "Tampered compilation plan was accepted");
            const auto copiedSwf = artifactDir.path() + "/source.swf";
            check(QFile::copy(dir + "/square-C.swf", copiedSwf),
                  "Could not create mutable artifact source");
            const auto firstArtifact = artifacts.ensure(copiedSwf,
                                                        QCoreApplication::applicationFilePath());
            check(!firstArtifact.isEmpty() && artifacts.inspect(copiedSwf).current,
                  "Initial source-hash artifact was not current");
            QFile mutated(copiedSwf);
            check(mutated.open(QIODevice::Append) && mutated.write("x", 1) == 1,
                  "Could not mutate artifact source");
            mutated.close();
            check(!artifacts.inspect(copiedSwf).current,
                  "Changed SWF source incorrectly reused the old artifact");
            check(!artifacts.inspect(copiedSwf).codeCurrent,
                  "Changed SWF source incorrectly reused compilation metadata");
            const auto secondArtifact = artifacts.ensure(copiedSwf,
                                                         QCoreApplication::applicationFilePath());
            check(!secondArtifact.isEmpty() && secondArtifact != firstArtifact &&
                      artifacts.inspect(copiedSwf).current,
                  "Changed SWF source did not receive a new artifact");
            auto manifest = nsr::RunnableManifest::read(
                artifacts.manifestPath(dir + "/square-C.swf"));
            manifest.target = "mismatched-target";
            manifest.write(artifacts.manifestPath(dir + "/square-C.swf"));
            check(!artifacts.inspect(dir + "/square-C.swf").current,
                  "Artifact with mismatched target ABI was reused");
        }
        s.open(dir + "/shape1-max-styles-demo.swf");
        check(s.movie->shapes.contains(120) &&
                  !s.movie->warnings.join(" ").contains("Shape 120:"),
              "Shape1 count 255 was incorrectly read as an extended style count");
        s.open(dir + "/shape4-fill0-direction-demo.swf");
        const auto shape4 = s.movie->shapes.value(122);
        const auto shape4Path = shape4.layers.empty() ? QPainterPath{}
                                                       : shape4.layers.front().path;
        const auto shape4Start = shape4Path.elementCount() > 0
                                     ? shape4Path.elementAt(0)
                                     : QPainterPath::Element{};
        const auto shape4Next = shape4Path.elementCount() > 1
                                    ? shape4Path.elementAt(1)
                                    : QPainterPath::Element{};
        check(shape4.fillRule == Qt::WindingFill &&
                  shape4Path.fillRule() == Qt::WindingFill,
              "Shape4 UsesFillWindingRule was not preserved by the shape renderer");
        check(shape4Path.elementCount() >= 5 &&
                  qFuzzyCompare(shape4Start.x, 0.) && qFuzzyCompare(shape4Start.y, 0.) &&
                  qFuzzyCompare(shape4Next.x, 0.) && qFuzzyCompare(shape4Next.y, 40.),
              "FillStyle0 contour edges were not reversed before stitching");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(240, 40, 40),
              "Shape4 FillStyle0 contour did not render with its parsed style");
        s.open(dir + "/shape-open-fill-edge-link-demo.swf");
        const auto linkedFillPath = s.movie->shapes.value(123).layers.front().path;
        check(linkedFillPath.contains(QPointF(5., 5.)),
              "Out-of-order fill edges were not linked at both contour ends");
        check(s.movie->render(0, {650, 550}).pixelColor(120, 110) == QColor(240, 40, 40),
              "Out-of-order fill contour did not reach the rendered image");
        s.open(dir + "/square-C.swf");
        check(s.playable && s.capabilityState() == "interactive",
              "Simple movie capability was not interactive");
        auto image = s.movie->render(0, {650, 550});
        check(image.pixelColor(110, 110) == QColor(55, 201, 235), "Shape fill incorrect");
        check(image.pixelColor(10, 10) == QColor(24, 34, 52), "Background incorrect");
        const QVector<nsr::RuntimeRenderItem> runtimeItems{
            {1, 0, QTransform::fromTranslate(300., 200.), 1.}};
        const auto composedImage = s.movie->render(0, {650, 550}, -1, nullptr, runtimeItems);
        check(composedImage.pixelColor(310, 210) == QColor(55, 201, 235),
              "Runtime-created display object was not composited over the timeline");
        s.open(dir + "/stage-edge-clip-demo.swf");
        const auto stageClipImage = s.movie->render(0, {650, 650});
        check(stageClipImage.pixelColor(110, 585) == QColor(240, 40, 40) &&
                  stageClipImage.pixelColor(110, 605) == QColor(Qt::black) &&
                  stageClipImage.pixelColor(10, 10) == QColor(Qt::black),
              "Stage overflow was not clipped to the fitted stage with black letterboxing");
        {
            nsr::QtDisplaySurface canvas;
            QImage stageImage(400, 200, QImage::Format_ARGB32_Premultiplied);
            stageImage.fill(QColor(240, 40, 40));
            canvas.resize(600, 600);
            canvas.present(stageImage);
            canvas.show();
            app.processEvents();
            const auto presented = canvas.grab().toImage();
            check(presented.pixelColor(300, 20) == QColor(Qt::black) &&
                      presented.pixelColor(300, 300) == QColor(240, 40, 40),
                  "Runner letterbox bars were not black around the aspect-fitted movie stage");
            QImage edge(400, 200, QImage::Format_ARGB32_Premultiplied);
            edge.fill(Qt::black);
            for (int y = 0; y < edge.height(); ++y)
                for (int x = edge.width() / 2; x < edge.width(); ++x)
                    edge.setPixelColor(x, y, Qt::white);
            canvas.present(edge);
            const auto sharp = canvas.grab().toImage();
            const auto pixelAtLogical = [](const QImage &image, int x, int y) {
                const auto dpr = image.devicePixelRatio();
                return image.pixelColor(qRound(x * dpr), qRound(y * dpr));
            };
            check(pixelAtLogical(sharp, 250, 300) == QColor(Qt::black) &&
                      pixelAtLogical(sharp, 350, 300) == QColor(Qt::white),
                  "Filtered stage scaling changed solid-color regions");
            canvas.resize(601, 600);
            canvas.setScaleMode(nsr::DisplayScaleMode::StretchToFit);
            const auto filtered = canvas.grab().toImage();
            const auto edgeRed = pixelAtLogical(filtered, 300, 300).red();
            check(edgeRed > 0 && edgeRed < 255,
                  "Fractional display scaling must filter the stage edge rather than pixelate it");
            canvas.hide();
        }
        const auto levelTestSpeed = s.speed;
        s.speed = 1.;
        s.open(dir + "/host-level-goto-action-reentry-demo.swf");
        s.resume();
        s.advance(frameSecondsAt30Fps);
        s.advance(frameSecondsAt30Fps);
        s.advance(frameSecondsAt30Fps);
        const auto levelGotoReentryState = s.debugScalarState();
        check(levelGotoReentryState.value("avm1.clip._level3.currentFrame").toDouble(-1.) == 1. &&
                  levelGotoReentryState.value("avm1.clip._level3.frameEntries").toDouble(-1.) == 3. &&
                  levelGotoReentryState.value("avm1.clip._level3.x").toDouble(-1.) == 77.,
              ("A loaded-level GotoFrame did not enter the destination frame action: frame=" +
               std::to_string(levelGotoReentryState.value("avm1.clip._level3.currentFrame").toDouble(-1.)) +
               " entries=" +
               std::to_string(levelGotoReentryState.value("avm1.clip._level3.frameEntries").toDouble(-1.)) +
               " x=" + std::to_string(levelGotoReentryState.value("avm1.clip._level3.x").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-clone-entry-order-demo.swf");
        s.resume();
        for (int cloneOrderTick = 0; cloneOrderTick < 2; ++cloneOrderTick)
            s.advance(frameSecondsAt30Fps);
        const auto loadedCloneOrderState = s.debugScalarState();
        check(loadedCloneOrderState.value("avm1.clip._level3.x").toDouble(-1.) == 99.,
              ("A loaded-level CloneSprite frame action overtook an already queued child entry: x=" +
               std::to_string(loadedCloneOrderState.value("avm1.clip._level3.x").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-clone-player-order-demo.swf");
        for (int clonePlayerOrderTick = 0; clonePlayerOrderTick < 3;
             ++clonePlayerOrderTick)
            s.advance(frameSecondsAt30Fps);
        const auto loadedClonePlayerOrderState = s.debugScalarState();
        check(loadedClonePlayerOrderState.value("avm1.clip._level2.x").toDouble(-1.) == 30.,
              ("A loaded-level child did not retain its frame-3 player-list position: x=" +
               std::to_string(loadedClonePlayerOrderState.value(
                   "avm1.clip._level2.x").toDouble(-1.))).c_str());
        s.advance(frameSecondsAt30Fps);
        const auto loadedClonePlayerOrderSettledState = s.debugScalarState();
        check(loadedClonePlayerOrderSettledState.value("avm1.clip._level2.x").toDouble(-1.) == 99.,
              ("A clone created before level 3 did not retain its older player-list position: x=" +
               std::to_string(loadedClonePlayerOrderSettledState.value(
                   "avm1.clip._level2.x").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-inline-clone-order-demo.swf");
        for (int inlineCloneOrderTick = 0; inlineCloneOrderTick < 4;
             ++inlineCloneOrderTick)
            s.advance(frameSecondsAt30Fps);
        const auto inlineCloneOrderState = s.debugScalarState();
        check(inlineCloneOrderState.value("avm1.clip._level2.x").toDouble(-1.) == 30.,
              ("A CloneSprite frame-1 action overtook the loaded level's later child action: x=" +
               std::to_string(inlineCloneOrderState.value(
                   "avm1.clip._level2.x").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-queued-clone-order-demo.swf");
        for (int queuedCloneOrderTick = 0; queuedCloneOrderTick < 4;
             ++queuedCloneOrderTick)
            s.advance(frameSecondsAt30Fps);
        const auto queuedCloneOrderState = s.debugScalarState();
        check(queuedCloneOrderState.value("avm1.clip._level2.x").toDouble(-1.) == 99.,
              ("A newly queued CloneSprite frame action overtook the already queued sibling: x=" +
               std::to_string(queuedCloneOrderState.value(
                   "avm1.clip._level2.x").toDouble(-1.))).c_str());
        for (int queuedCloneEntryTick = 0; queuedCloneEntryTick < 2;
             ++queuedCloneEntryTick)
            s.advance(frameSecondsAt30Fps);
        const auto queuedCloneEntryState = s.debugScalarState();
        check(queuedCloneEntryState.value(
                  "avm1.clip._level2.lateClone.frameEntries").toDouble(-1.) == 2.,
              ("A queued CloneSprite entered its repeating first-frame action at the wrong time: entries=" +
               std::to_string(queuedCloneEntryState.value(
                   "avm1.clip._level2.lateClone.frameEntries").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-regular-frame-entry-order-demo.swf");
        for (int regularFrameEntryTick = 0; regularFrameEntryTick < 4;
             ++regularFrameEntryTick)
            s.advance(frameSecondsAt30Fps);
        const auto regularFrameEntryOrderState = s.debugScalarState();
        check(regularFrameEntryOrderState.value("avm1.clip._level2.x").toDouble(-1.) == 30.,
              ("Loaded-level regular frame entry order changed: x=" +
               std::to_string(regularFrameEntryOrderState.value(
                   "avm1.clip._level2.x").toDouble(-1.))).c_str());
        s.open(dir + "/avm1-static-display-list-refresh-work-demo.swf");
        s.setExecutionMetricsEnabled(true);
        s.advance(3. / (s.movie->swf.fps * s.speed));
        const auto staticDisplayChildVisits = s.metrics.timelineChildEntriesVisited;
        check(staticDisplayChildVisits <= 1000,
              ("Unchanged display-list children were revisited across timeline refresh sweeps: entries=" +
               std::to_string(staticDisplayChildVisits)).c_str());
        s.setExecutionMetricsEnabled(false);
        s.open(dir + "/loaded-level-first-div-order-demo.swf");
        s.resume();
        // Match the worker's pre-READY frame prime before the two asserted stages.
        s.advance(frameSecondsAt30Fps);
        for (int firstDivOrderTick = 0; firstDivOrderTick < 2; ++firstDivOrderTick)
            s.advance(frameSecondsAt30Fps);
        const auto firstDivOrderState = s.debugScalarState();
        check(firstDivOrderState.value("avm1.clip._level2.x").toDouble(-1.) == 30.,
              ("Loaded Hase/Wanze GotoFrame/Play order changed the Wanze marker: x=" +
               std::to_string(firstDivOrderState.value(
                   "avm1.clip._level2.x").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-wanze-self-goto-play-entry-demo.swf");
        s.resume();
        for (int selfGotoEntryTick = 0; selfGotoEntryTick < 6; ++selfGotoEntryTick)
            s.advance(frameSecondsAt30Fps);
        const auto selfGotoEntryState = s.debugScalarState();
        check(selfGotoEntryState.value(
                  "avm1.clip._level2.hase_3.nestedEntry.frameEntries").toDouble(-1.) == 2.,
              ("A loaded child missed its placing-pass and clip-list frame entries: entries=" +
               std::to_string(selfGotoEntryState.value(
                   "avm1.clip._level2.hase_3.nestedEntry.frameEntries").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-nested-child-entry-control-demo.swf");
        s.resume();
        for (int nestedEntryControlTick = 0; nestedEntryControlTick < 6; ++nestedEntryControlTick)
            s.advance(frameSecondsAt30Fps);
        const auto nestedEntryControlState = s.debugScalarState();
        check(nestedEntryControlState.value(
                  "avm1.clip._level2.hase_3.nestedEntry.frameEntries").toDouble(-1.) == 2.,
              ("A loaded nested child missed its recurring frame entry: entries=" +
               std::to_string(nestedEntryControlState.value(
                   "avm1.clip._level2.hase_3.nestedEntry.frameEntries").toDouble(-1.))).c_str());
        s.open(dir + "/avm1-clone-nested-queue-swf4-demo.swf");
        s.resume();
        for (int cloneNestedQueueTick = 0; cloneNestedQueueTick < 6; ++cloneNestedQueueTick)
            s.advance(frameSecondsAt30Fps);
        const auto cloneNestedQueueState = s.debugScalarState();
        check(cloneNestedQueueState.value("avm1.clip._level3.clone.y").toDouble(-1.) == 1.,
              ("A CloneSprite nested entry overtook a sibling frame action queued earlier in the player pass: y=" +
               std::to_string(cloneNestedQueueState.value("avm1.clip._level3.clone.y").toDouble(-1.))).c_str());
        s.speed = levelTestSpeed;
        s.speed = 1.;
        s.open(dir + "/host-stopped-level-self-goto-demo.swf");
        s.resume();
        for (int stoppedLevelTick = 0; stoppedLevelTick < 6; ++stoppedLevelTick)
            s.advance(frameSecondsAt30Fps);
        const auto stoppedLevelGotoState = s.debugScalarState();
        check(stoppedLevelGotoState.value("avm1.clip._root.playing").toDouble(-1.) == 0. &&
                  stoppedLevelGotoState.value("avm1.clip._level3.frameEntries").toDouble(-1.) == 6. &&
                  stoppedLevelGotoState.value("avm1.clip._level3.x").toDouble(-1.) == 77.,
              ("A stopped host did not drain its loaded level's same-pass destination action: host=" +
               std::to_string(stoppedLevelGotoState.value("avm1.clip._root.playing").toDouble(-1.)) +
               " entries=" +
               std::to_string(stoppedLevelGotoState.value("avm1.clip._level3.frameEntries").toDouble(-1.)) +
               " x=" +
               std::to_string(stoppedLevelGotoState.value("avm1.clip._level3.x").toDouble(-1.))).c_str());
        s.speed = levelTestSpeed;
        s.open(dir + "/level-stack-root-demo.swf");
        const auto levelStackImage = s.renderFrame({650, 550});
        check(levelStackImage.pixelColor(110, 110) == QColor(240, 40, 40),
              "Loaded AVM1 level artwork painted over the host stage before any timeline navigation");
        s.open(dir + "/level-stack-request-demo.swf");
        const auto unrequestedLevelStackImage = s.renderFrame({650, 550});
        check(unrequestedLevelStackImage.pixelColor(110, 110) == QColor(240, 40, 40),
              "Loaded AVM1 levels were hidden before host timeline navigation");
        s.resume();
        s.advance(frameSecondsAt30Fps);
        const auto loadedLevelState = s.debugScalarState();
        check(loadedLevelState.value("avm1.clip._level3.totalFrames").toDouble() > 0. &&
                  loadedLevelState.value("avm1.clip._level2.totalFrames").toDouble() > 0.,
              "AVM1 local level loads were not ready when the player tick returned");
        for (int loadFrame = 1; loadFrame < 5; ++loadFrame)
            s.advance(frameSecondsAt30Fps);
        const auto requestedLevelStackImage = s.renderFrame({650, 550});
        const auto requestedLevelState = s.debugScalarState();
        check(requestedLevelStackImage.pixelColor(110, 110) == QColor(40, 220, 80),
              ("Requested AVM1 levels did not stack above _level0 in ascending level order: tick=" +
               std::to_string(s.tick) + " f2=" +
               std::to_string(requestedLevelState.value("avm1.clip._level2.currentFrame").toDouble(-1.)) +
               " f3=" +
               std::to_string(requestedLevelState.value("avm1.clip._level3.currentFrame").toDouble(-1.))).c_str());
        s.open(dir + "/level-empty-first-frame-demo.swf");
        s.speed = levelTestSpeed;
        const auto loadedAtOpenState = s.debugScalarState();
        check(loadedAtOpenState.value("avm1.clip._level3.totalFrames").toDouble() == 0. &&
                  loadedAtOpenState.value("avm1.clip._level2.totalFrames").toDouble() == 0.,
              "AVM1 local level loads completed before the first player tick");
        s.resume();
        s.advance(frameSecondsAt30Fps);
        const auto loadedAtTickBoundaryState = s.debugScalarState();
        check(loadedAtTickBoundaryState.value("avm1.clip._level3.totalFrames").toDouble() > 0. &&
                  loadedAtTickBoundaryState.value("avm1.clip._level2.totalFrames").toDouble() > 0.,
              "AVM1 local level loads were not ready at the first player tick boundary");
        for (int levelScriptTick = 1; levelScriptTick < 3; ++levelScriptTick)
            s.advance(frameSecondsAt30Fps);
        const auto levelScriptState = s.debugScalarState();
        check(levelScriptState.value("avm1.clip._level3.x").toDouble(-1.) == 77. &&
              levelScriptState.value("avm1.clip._level2.width").toDouble(-1.) == 0.,
              ("A loaded AVM1 level did not run its own frame-1 action block at the instantiation frame: tick=" +
               std::to_string(s.tick) + " f2=" +
               std::to_string(levelScriptState.value("avm1.clip._level2.currentFrame").toDouble(-1.)) +
               " f3=" +
               std::to_string(levelScriptState.value("avm1.clip._level3.currentFrame").toDouble(-1.)) +
               " x3=" + std::to_string(levelScriptState.value("avm1.clip._level3.x").toDouble(-1.)) +
               " w2=" + std::to_string(levelScriptState.value("avm1.clip._level2.width").toDouble(-1.))).c_str());
        s.speed = 1.;
        s.open(dir + "/loaded-level-rng-loop-demo.swf");
        for (int levelRngTick = 0; levelRngTick < 20; ++levelRngTick)
            s.advance(frameSecondsAt30Fps);
        const auto loadedLevelRngLoopState = s.debugScalarState();
        check(loadedLevelRngLoopState.value("avm1.player.rng_draw_count").toDouble(-1.) == 4.,
              ("A loaded child clip did not re-enter its frame-1 action after the frame-6 goto: draws=" +
               std::to_string(loadedLevelRngLoopState.value(
                   "avm1.player.rng_draw_count").toDouble(-1.))).c_str());
        s.open(dir + "/loaded-level-rng-loop-running-host-demo.swf");
        s.speed = 1.;
        for (int runningHostTick = 0; runningHostTick < 7; ++runningHostTick)
            s.advance(frameSecondsAt30Fps);
        const auto runningHostRngLoopState = s.debugScalarState();
        check(runningHostRngLoopState.value("avm1.player.rng_draw_count").toDouble(-1.) == 2.,
              ("A running host did not advance its stopped loaded-level child through the frame-6 goto: draws=" +
               std::to_string(runningHostRngLoopState.value(
                   "avm1.player.rng_draw_count").toDouble(-1.))).c_str());
        s.open(dir + "/host-level-goto-frame-binding-demo.swf");
        s.speed = 1.;
        s.resume();
        for (int levelGotoTick = 0; levelGotoTick < 3; ++levelGotoTick)
            s.advance(frameSecondsAt30Fps);
        const auto levelGotoState = s.debugScalarState();
        // Per-instance debug bounds are compiled out in the scalars-off
        // Release configuration. Keep the runtime frame/entry/child assertions
        // there, and pin the debug width only in diagnostic-enabled builds.
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
        const bool levelGotoWidthBound =
            levelGotoState.value("avm1.clip._level3.width").toDouble(-1.) == 40.;
#else
        const bool levelGotoWidthBound = true;
#endif
        check(levelGotoState.value("avm1.clip._level3.currentFrame").toDouble(-1.) == 2. &&
                  levelGotoState.value("avm1.clip._level3.frameEntries").toDouble(-1.) == 3. &&
                  levelGotoState.value("avm1.clip._level3.playing").toDouble(-1.) == 0. &&
                  levelGotoState.value("avm1.clip._level3.childCount").toDouble(-1.) == 1. &&
                  levelGotoWidthBound,
              ("An explicitly navigated level did not bind the frame it stopped on: frame=" +
               std::to_string(levelGotoState.value("avm1.clip._level3.currentFrame").toDouble(-1.)) +
               " entries=" +
               std::to_string(levelGotoState.value("avm1.clip._level3.frameEntries").toDouble(-1.)) +
               " playing=" +
               std::to_string(levelGotoState.value("avm1.clip._level3.playing").toDouble(-1.)) +
               " children=" +
               std::to_string(levelGotoState.value("avm1.clip._level3.childCount").toDouble(-1.)) +
               " width=" +
               std::to_string(levelGotoState.value("avm1.clip._level3.width").toDouble(-1.))).c_str());
        s.speed = levelTestSpeed;
        s.open(dir + "/avm1-drag-start-end-demo.swf");
        s.resume();
        check(!s.movie->clipActionsAtPoint(0, QPointF(110, 110), s.resolution).isEmpty(),
              "Drag fixture has no hit-tested ClipAction target");
        const auto dragPosition = [&s] {
            const auto state = s.debugScalarState();
            return QPointF(state.value("avm1.clip._root.dragger.x").toDouble(-1.),
                           state.value("avm1.clip._root.dragger.y").toDouble(-1.));
        };
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        const QVector<QPoint> circularPath{QPoint(150, 110), QPoint(150, 150),
                                           QPoint(110, 150), QPoint(110, 110)};
        const QVector<QPointF> circularPositions{QPointF(140., 100.), QPointF(140., 140.),
                                                  QPointF(100., 140.), QPointF(100., 100.)};
        for (qsizetype i = 0; i < circularPath.size(); ++i) {
            const auto &point = circularPath[i];
            s.enqueueInput({"mousemove", double(point.x()), double(point.y()), false});
            s.advance(0.);
            const auto actualPosition = dragPosition();
            check(actualPosition == circularPositions[i],
                  ("AVM1 unconstrained drag missed circular point: expected " +
                   QString::number(circularPositions[i].x()) + "," +
                   QString::number(circularPositions[i].y()) + " got " +
                   QString::number(actualPosition.x()) + "," +
                   QString::number(actualPosition.y())).toStdString().c_str());
        }
        const auto draggedImage = s.renderFrame({650, 550});
        const auto dragStarted = nsr::avmTruthy(s.avm1GlobalProperty("dragStarted"));
        check(dragStarted && dragPosition() == QPointF(100., 100.) &&
                  draggedImage.pixelColor(110, 110) == QColor(240, 40, 40),
              "AVM1 StartDrag did not follow an unconstrained circular pointer path");
        s.enqueueInput({"mouse", 110, 110, false});
        s.advance(0.);
        s.enqueueInput({"mousemove", 260, 210, false});
        s.advance(0.);
        const auto releasedImage = s.renderFrame({650, 550});
        check(dragPosition() == QPointF(100., 100.) &&
                  releasedImage.pixelColor(110, 110) == QColor(240, 40, 40) &&
                  releasedImage.pixelColor(260, 210) == QColor(24, 34, 52),
              "AVM1 EndDrag did not stop following pointer movement");
        nsr::AvmSession nestedDrag;
        nestedDrag.open(dir + "/avm1-drag-nested-parent-demo.swf");
        nestedDrag.resolution = {650, 550};
        nestedDrag.resume();
        nestedDrag.enqueueInput({"mousemove", 210, 160, false});
        nestedDrag.advance(0.);
        nestedDrag.advance(1. / nestedDrag.movie->swf.fps);
        const auto dragRootValue = nestedDrag.avm1GlobalProperty("_root");
        const auto dragRoot = std::get_if<nsr::AvmObjectPtr>(&dragRootValue);
        const auto dragContainerValue = dragRoot && *dragRoot
                                              ? (*dragRoot)->get("container")
                                              : nsr::AvmValue(std::monostate{});
        const auto dragContainer = std::get_if<nsr::AvmObjectPtr>(&dragContainerValue);
        const auto dragTargetValue = dragContainer && *dragContainer
                                           ? (*dragContainer)->get("dragger")
                                           : nsr::AvmValue(std::monostate{});
        const auto dragTarget = std::get_if<nsr::AvmObjectPtr>(&dragTargetValue);
        // This fixture's frame-1 ActionStartDrag is executed with the initial
        // pointer already published. Seed the same active center-locked,
        // horizontal-only drag state here so the next input isolates
        // pointer-to-parent mapping and verifies the fixed y constraint.
        nestedDrag.avm1DraggedObject = dragTarget ? *dragTarget : nsr::AvmObjectPtr{};
        nestedDrag.dragOffset = {};
        nestedDrag.dragConstrained = true;
        nestedDrag.dragBounds = QRectF(0., 100., 300., 0.);
        nestedDrag.enqueueInput({"mousemove", 250, 190, false});
        nestedDrag.advance(0.);
        const QPointF nestedDraggedPosition(
            dragTarget && *dragTarget
                ? nsr::avmNumber((*dragTarget)->get("x")) : -1.,
            dragTarget && *dragTarget
                ? nsr::avmNumber((*dragTarget)->get("y")) : -1.);
        const auto nestedDragStarted =
            nsr::avmTruthy(nestedDrag.avm1GlobalProperty("dragStarted"));
        check(nestedDragStarted &&
                  nestedDraggedPosition == QPointF(150., 100.),
              ("Center-locked AVM1 drag did not map the pointer through its translated parent: got " +
               QString::number(nestedDraggedPosition.x()) + "," +
               QString::number(nestedDraggedPosition.y())).toStdString().c_str());
        const auto testConstrainedDrag = [&s, &dir, &dragPosition](const QString &fixture,
                                                                   QPointF expected) {
            s.open(dir + "/" + fixture);
            s.resume();
            s.enqueueInput({"mouse", 110, 110, true});
            s.advance(0.);
            s.enqueueInput({"mousemove", 210, 210, false});
            s.advance(0.);
            check(nsr::avmTruthy(s.avm1GlobalProperty("dragStarted")) &&
                      dragPosition() == expected,
                  ("AVM1 constrained StartDrag failed for " + fixture).toStdString().c_str());
        };
        testConstrainedDrag("avm1-drag-horizontal-demo.swf", {200., 100.});
        testConstrainedDrag("avm1-drag-vertical-demo.swf", {100., 200.});
        s.open(dir + "/as3-timeline.swf");
        check(s.playable, "AS3 flag alone incorrectly requires scripts");
        s.open(dir + "/nested.swf");
        check(s.playable, "Nested sprite not supported");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Nested sprite render incorrect");
        s.open(dir + "/nested-frame-action-demo.swf");
        check(s.playable && !s.paused && s.movie->sprites.value(3).frameScripts.contains(0),
              "Nested sprite Stop action incorrectly stopped the root timeline");
        s.open(dir + "/late-timeline-binding-demo.swf");
        {
            const auto rootValue = s.avm2GlobalProperty(0, "root");
            const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
            check(root && *root, "Late timeline fixture did not construct its document root");
            const auto wrapperValue = (*root)->get("wrapper");
            const auto wrapper = std::get_if<nsr::AvmObjectPtr>(&wrapperValue);
            check(wrapper && *wrapper, "Late timeline wrapper was not bound");
            const auto controlValue = (*wrapper)->get("control");
            const auto control = std::get_if<nsr::AvmObjectPtr>(&controlValue);
            check(control && *control && nsr::avmNumber((*control)->get("x")) == 850.,
                  "Late timeline control did not start offstage");
            auto scripts = std::make_shared<nsr::AvmObject>();
            int delayedFrameCalls = 0;
            scripts->set("1", nsr::AvmFunction([&delayedFrameCalls](const std::vector<double> &) {
                return double(++delayedFrameCalls);
            }));
            (*wrapper)->set("__frameScripts", scripts);
            s.advance(1. / s.movie->swf.fps);
            check(nsr::avmNumber((*control)->get("x")) == 850. && delayedFrameCalls == 0,
                  "Late timeline control advanced before its placement age");
            s.advance(1. / s.movie->swf.fps);
            check(nsr::avmNumber((*control)->get("x")) == 150. &&
                      nsr::avmTruthy((*control)->get("visible")) && delayedFrameCalls == 1,
                  "Late timeline control did not animate into its composed onstage position");
        }
        s.open(dir + "/animated-child.swf");
        check(s.playable, "Animated child rejected");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Child frame 0 mismatch");
        check(s.movie->render(1, {650, 550}).pixelColor(210, 110) == QColor(55, 201, 235),
              "Single-frame parent froze child timeline");
        s.open(dir + "/nested-replace-demo.swf");
        check(s.playable && s.movie->swf.frames == 3 && s.movie->timeline.frames[1].isEmpty() &&
                  !s.movie->timeline.frames[2].isEmpty(),
              "Nested replace/remove demo timeline was not parsed");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235) &&
                  s.movie->render(1, {650, 550}).pixelColor(110, 110) == QColor(24, 34, 52) &&
                  !s.movie->render(2, {650, 550}).isNull(),
              "Nested child failed after parent removal and replacement");
        s.open(dir + "/native-demo.swf");
        check(s.playable && s.compilation.compiled == 2, "Native demo not playable");
        nsr::AvmSession interpretedOnly;
        interpretedOnly.open(dir + "/native-demo.swf", false);
        check(interpretedOnly.playable && interpretedOnly.compilation.compiled == 0 &&
                  interpretedOnly.compilation.interpreted == 2,
              "No-compile mode did not load the SWF through the interpreter path");
        s.speed = 2;
        s.advance(.2);
        check(s.tick == 12, "Speed control does not affect timeline");
        s.paused = true;
        s.advance(.1);
        check(s.tick == 12, "Paused movie advanced");
        s.resolution = {1300, 1100};
        check(s.movie->render(s.tick, s.resolution).size() == QSize(1300, 1100),
              "Resolution mismatch");
        s.scheduleTimer(2., true, [] {});
        QTemporaryDir tmp;
        check(tmp.isValid(), "Temporary directory failure");
        auto state = tmp.path() + "/test.nsstate";
        s.save(state);
        auto data = bytes(state);
        check(!data.contains("bytecode") && !data.contains("compiled"),
              "Save contains compiled data");
        check(QJsonDocument::fromJson(data).object().value("timers").toArray().size() == 1,
              "Save did not serialize pending timer metadata");
        nsr::AvmSession restored;
        restored.restore(state);
        check(restored.tick == s.tick && restored.speed == s.speed &&
                  restored.resolution == s.resolution && restored.paused,
              "State did not round-trip");
        check(restored.compilation.compiled == 2 && restored.compiler->invoke(0, 1, {18.5}) == 42,
              "State restore did not rebuild native code");
        const auto nativeRestoredTick = restored.tick;
        // The compact AVM2 demo is a checked-in, generated SWF fixture. Keep
        // this test independent from Bubble Tanks while exercising script
        // startup, frame advancement, rendering, and state serialization.
        s.open(dir + "/avm2-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "AVM2 demo SWF not playable");
        s.advance(0.1);
        if (s.tick != 6)
            throw std::runtime_error("AVM2 demo timeline did not advance: " +
                                     std::to_string(s.tick));
        s.paused = true;
        auto avm2State = tmp.path() + "/avm2-demo.nsstate";
        s.save(avm2State);
        nsr::AvmSession avm2Restored;
        avm2Restored.restore(avm2State);
        check(avm2Restored.tick == 6 && avm2Restored.playable,
              "AVM2 demo state did not round-trip");
        s.open(dir + "/avm2-startup-listener-demo.swf");
        std::string startupDiagnostic =
            "AVM2 startup-listener fixture did not parse cleanly: playable=" +
            std::to_string(s.playable ? 1 : 0) + " abc=" + std::to_string(s.movie->abc.size());
        if (!s.movie->abc.empty())
            startupDiagnostic += " names=" +
                                 std::to_string(s.movie->abc.front().names.size());
        check(s.playable && s.movie->abc.size() == 1 && s.movie->abc.front().names.size() == 5,
              startupDiagnostic.c_str());
        check(s.movie->abc.front().names.size() == 5 &&
                  s.movie->abc.front().names[2] == "mouseDown" &&
                  s.movie->abc.front().names[3] == "addEventListener" &&
                  s.movie->abc.front().names[4] == "hit" &&
                  std::holds_alternative<std::monostate>(s.avm2GlobalProperty(0, "hit")),
              "AVM2 startup-listener multinames were not decoded");
        s.enqueueInput({"mouse", 100, 100, true});
        s.advance(frameSecondsAt30Fps);
        check(nsr::avmNumber(s.avm2GlobalProperty(0, "hit")) == 42.,
              "SWF startup listener did not receive launcher input");
        const auto stageValue = s.avm2GlobalProperty(0, "stage");
        const auto stageObject = std::get_if<nsr::AvmObjectPtr>(&stageValue);
        double receivedPointerX = std::numeric_limits<double>::quiet_NaN();
        double receivedPointerY = std::numeric_limits<double>::quiet_NaN();
        if (stageObject && *stageObject) {
            (*stageObject)->addEventListener(
                "mouseDown", [&receivedPointerX, &receivedPointerY](const std::vector<double> &args) {
                    if (args.size() >= 2) {
                        receivedPointerX = args[0];
                        receivedPointerY = args[1];
                    }
                    return 0.;
                });
        }
        const auto originalPointerResolution = s.resolution;
        s.resolution = nsr::workerViewportForScale({800, 500}, nsr::workerDefaultScaleFactor);
        const QRectF pointerStage(s.movie->swf.x, s.movie->swf.y,
                                  s.movie->swf.width, s.movie->swf.height);
        const auto pointerScale = std::min(s.resolution.width() / pointerStage.width(),
                                           s.resolution.height() / pointerStage.height());
        const QPointF pointerOffset(
            (s.resolution.width() - pointerStage.width() * pointerScale) / 2.,
            (s.resolution.height() - pointerStage.height() * pointerScale) / 2.);
        const QPointF expectedStagePoint(pointerStage.left() + 180., pointerStage.top() + 140.);
        const QPointF resizedPointer(
            pointerOffset.x() + (expectedStagePoint.x() - pointerStage.left()) * pointerScale,
            pointerOffset.y() + (expectedStagePoint.y() - pointerStage.top()) * pointerScale);
        s.enqueueInput({"mouse", resizedPointer.x(), resizedPointer.y(), false});
        s.advance(0.);
        s.enqueueInput({"mouse", resizedPointer.x(), resizedPointer.y(), true});
        s.advance(0.);
        check(stageObject && *stageObject &&
                  std::abs(receivedPointerX - expectedStagePoint.x()) < 0.01 &&
                  std::abs(receivedPointerY - expectedStagePoint.y()) < 0.01 &&
                  std::abs(s.pointerStagePosition.x() - expectedStagePoint.x()) < 0.01 &&
                  std::abs(s.pointerStagePosition.y() - expectedStagePoint.y()) < 0.01,
              "Resized physical viewport coordinates were not mapped back to stage space");
        s.resolution = originalPointerResolution;
        s.open(dir + "/avm2-long-demo.swf");
        check(s.playable && s.movie->swf.frames == 24,
              "Long AVM2 corpus fixture was not playable");
        s.advance(0.5);
        check(s.tick > 6 && s.tick < 24 * 6,
              "Long AVM2 timeline did not advance deterministically");
        s.paused = true;
        const auto longState = tmp.path() + "/avm2-long-demo.nsstate";
        const auto longTick = s.tick;
        s.save(longState);
        nsr::AvmSession longRestored;
        longRestored.restore(longState);
        check(longRestored.playable && longRestored.tick == longTick &&
                  longRestored.movie->swf.frames == 24,
              "Long AVM2 corpus save-state did not round-trip");
        s.open(dir + "/avm1-long-demo.swf");
        check(s.playable && s.movie->swf.frames == 1,
              "Long AVM1 corpus fixture was not playable");
        const auto avm1Tick = s.tick;
        s.advance(0.1);
        check(s.tick > avm1Tick, "Long AVM1 action stream did not advance deterministically");
        for (const auto name : {"avm2-demo-fws.swf", "avm2-demo-zws.swf"}) {
            s.open(dir + "/" + name);
            check(s.playable && s.movie->swf.frames == 2,
                  "Compressed AVM2 demo container not playable");
            s.advance(0.1);
            check(s.tick == 6, "Compressed AVM2 demo timeline did not advance");
        }
        s.open(dir + "/avm2-property-exception-demo.swf");
        check(s.playable && s.movie->abc.size() == 1 && s.movie->abc.front().bodies.size() == 1 &&
                  nsr::avmNumber(s.avm2GlobalProperty(0, "value")) == 42.,
              "SWF-backed AVM2 property resolution or caught exception failed");
        s.open(dir + "/avm2-compatibility-alias-demo.swf");
        check(s.playable && nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasNet")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasGeom")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasStatus")),
              "SWF-backed portable compatibility alias lookup failed");
        s.open(dir + "/avm2-builtins-demo.swf");
        check(s.playable && nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasNet")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasGeom")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasStatus")),
              "Generated AVM2 built-in compatibility fixture failed");
        s.open(dir + "/avm2-rethrow-demo.swf");
        check(s.playable && nsr::avmTruthy(s.avm2GlobalProperty(0, "rethrow")),
              "SWF-backed nested rethrow handler failed");
        s.open(dir + "/avm2-finally-cleanup-demo.swf");
        check(s.playable && nsr::avmNumber(s.avm2GlobalProperty(0, "cleanup")) == 2.,
              "SWF-backed exception cleanup handler did not run");
        s.open(dir + "/symbolclass-demo.swf");
        check(s.playable && s.movie->documentClass == "DemoRoot" &&
                  s.movie->symbolClasses.value(1) == "ChildRoot",
              "SymbolClass demo metadata was not preserved");
        s.open(dir + "/exportassets-demo.swf");
        check(s.playable && s.movie->exports.value(1) == "rootShape" &&
                  !s.movie->exports.contains(999),
              "ExportAssets linkage metadata was not preserved safely");
        s.open(dir + "/sound-demo.swf");
        check(s.playable && s.movie->sounds.contains(7) && s.movie->sounds[7].samples == 4,
              "Sound demo asset was not decoded");
        s.open(dir + "/button-sound-envelope-demo.swf");
        check(s.movie->buttonSounds.value(71).size() == 4 &&
                  s.movie->buttonSounds.value(71).front().soundId == 70,
              "DefineButtonSound envelope levels shifted later transition IDs");
        s.open(dir + "/sound-mp3-latency-demo.swf");
        check(s.movie->sounds.value(12).latencySeek == -7 &&
                  s.movie->sounds.value(12).data == QByteArray::fromHex("fffb906473696e676c652d6d7033"),
              "DefineSound MP3 latency seek was discarded or included in frame data");
        s.open(dir + "/sound-adpcm-demo.swf");
        check(s.playable && s.movie->sounds.value(11).format == "ADPCM" &&
                  nsr::audioPayload(s.movie->sounds.value(11)).startsWith("RIFF"),
              "SWF ADPCM sound was not decoded to a playable WAV payload");
        s.open(dir + "/sound-timeline-demo.swf");
        check(s.playable && s.movie->timeline.frameSounds.value(0).size() == 1 &&
                  s.movie->timeline.frameSounds.value(0).front().soundId == 7 &&
                  s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().data == QByteArray("pcm-stream-block") &&
                  s.movie->streamSounds.front().format == "PCM LE" &&
                  nsr::audioPayload(s.movie->streamSounds.front()).startsWith("RIFF" ) &&
                  std::any_of(s.movie->assets.cbegin(), s.movie->assets.cend(),
                              [](const nsr::Asset &asset) { return asset.kind == "SoundStream"; }),
              "Timeline sound and stream metadata was not retained");
        const auto timelineSoundEvents = s.takeSoundEvents();
        check(std::any_of(timelineSoundEvents.cbegin(), timelineSoundEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.assetId == 7;
                          }),
              "StartSound did not dispatch a timeline sound event");
        s.open(dir + "/sound-sprite-timeline-demo.swf");
        const auto &soundSprite = s.movie->sprites[90];
        check(s.playable && s.movie->timeline.frameSounds.isEmpty() &&
                  soundSprite.frameSounds.value(0).size() == 1 &&
                  soundSprite.frameSounds.value(0).front().soundId == 7 &&
                  soundSprite.frameSounds.value(1).size() == 1 &&
                  soundSprite.frameSounds.value(1).front().soundId == 7,
              "Nested StartSound cues were not retained on their sprite timeline");
        auto spriteSoundEvents = s.takeSoundEvents();
        check(spriteSoundEvents.size() == 1 && spriteSoundEvents.front().assetId == 7,
              "Nested frame-zero sound did not fire exactly once when its sprite was placed");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        spriteSoundEvents = s.takeSoundEvents();
        check(s.tick == 1 && spriteSoundEvents.size() == 1 &&
                  spriteSoundEvents.front().assetId == 7,
              "Nested frame-one sound did not follow the sprite playhead");
        s.open(dir + "/avm1-sprite-sound-goto-demo.swf");
        const auto isHitCue = [](const nsr::SoundEvent &event) {
            return event.action == "start" && event.assetId == 7 && !event.stream &&
                   !event.syncNoMultiple;
        };
        spriteSoundEvents = s.takeSoundEvents();
        check(s.playable && spriteSoundEvents.size() == 2 &&
                  std::all_of(spriteSoundEvents.begin(), spriteSoundEvents.end(), isHitCue),
              "Startup goto lost the two StartSound tags before the clip returned to idle");
        s.advanceFrames(1);
        spriteSoundEvents = s.takeSoundEvents();
        check(spriteSoundEvents.size() == 2 &&
                  std::all_of(spriteSoundEvents.begin(), spriteSoundEvents.end(), isHitCue),
              "GotoFrame2 must cue both tags immediately and ignore the same-frame goto");
        s.advanceFrames(1);
        spriteSoundEvents = s.takeSoundEvents();
        check(spriteSoundEvents.size() == 1 && spriteSoundEvents.front().action == "stop" &&
                  spriteSoundEvents.front().assetId == 7 && !spriteSoundEvents.front().stream,
              "Ordinary advance must emit only the following frame's SyncStop");
        s.advanceFrames(1);
        spriteSoundEvents = s.takeSoundEvents();
        check(spriteSoundEvents.size() == 3 && spriteSoundEvents[0].assetId == 8 &&
                  spriteSoundEvents[0].action == "start" && spriteSoundEvents[0].syncNoMultiple &&
                  isHitCue(spriteSoundEvents[1]) && isHitCue(spriteSoundEvents[2]),
              "Multiple sprite seeks did not preserve the authored order of sound requests");
        s.advanceFrames(1);
        check(s.takeSoundEvents().empty(), "A clamped goto must skip the final frame's sound");
        s.advanceFrames(1);
        check(s.takeSoundEvents().empty(), "A parked clip replayed a skipped sound on the next tick");
        s.open(dir + "/clip-entry-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto entryOrderX = s.avm1GlobalProperty("x");
        const auto entryOrderY = s.avm1GlobalProperty("y");
        check(s.playable, "Clip entry order demo not playable");
        check(nsr::avmNumber(entryOrderX) == 5., "Clip entry order demo: parent did not set x");
        check(nsr::avmNumber(entryOrderY) == 5.,
              "Clip entry actions ran out of pre-order: the child read x before the parent set it");
        s.open(dir + "/avm1-stop-sounds-demo.swf");
        const auto stopSoundsRecords = nsr::Movie::decodeActionRecords(
            s.movie->frameScripts.value(0).front(), s.movie->swf.version);
        s.takeSoundEvents();
        check(s.playable, "SWF 3 StopSounds fixture did not parse");
        check(stopSoundsRecords.size() == 2 && stopSoundsRecords[0].opcode == 0x09 &&
                  stopSoundsRecords[0].payload.isEmpty() &&
                  stopSoundsRecords[1].opcode == 0x07 && stopSoundsRecords[1].offset == 1,
              "StopSounds consumed operands or shifted the following action");
        check(s.paused, "Following Stop action did not execute after StopSounds");
        check(s.executeActionRecords(stopSoundsRecords),
              "StopSounds failed when dispatched in an active action block");
        const auto stopSoundsEvents = s.takeSoundEvents();
        check(std::any_of(stopSoundsEvents.cbegin(), stopSoundsEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "stopAll";
                          }),
              "StopSounds did not queue a global runtime audio stop");
        s.open(dir + "/avm1-set-target2-demo.swf");
        const auto setTarget2Records = nsr::Movie::decodeActionRecords(
            s.movie->frameScripts.value(0).front(), s.movie->swf.version);
        const auto firstSetTarget2 = std::find_if(
            setTarget2Records.cbegin(), setTarget2Records.cend(),
            [](const auto &record) { return record.opcode == 0x20; });
        const auto setTarget2RootValue = s.avm1GlobalProperty("_root");
        const auto setTarget2Root = std::get_if<nsr::AvmObjectPtr>(&setTarget2RootValue);
        const auto clipValue = setTarget2Root && *setTarget2Root
                                   ? (*setTarget2Root)->get("clip")
                                   : nsr::AvmValue{};
        const auto otherValue = setTarget2Root && *setTarget2Root
                                    ? (*setTarget2Root)->get("other")
                                    : nsr::AvmValue{};
        const auto clipObject = std::get_if<nsr::AvmObjectPtr>(&clipValue);
        const auto otherObject = std::get_if<nsr::AvmObjectPtr>(&otherValue);
        check(s.playable && firstSetTarget2 != setTarget2Records.cend() &&
                  firstSetTarget2->payload.isEmpty() &&
                  std::next(firstSetTarget2) != setTarget2Records.cend() &&
                  std::next(firstSetTarget2)->offset == firstSetTarget2->offset + 1,
              "SetTarget2 was not decoded as a one-byte operandless action");
        const auto childNumber = clipObject && *clipObject
                                    ? nsr::avmNumber((*clipObject)->get("childValue"))
                                    : -999.;
        const auto rootNumber = nsr::avmNumber(s.avm1GlobalProperty("rootValue"));
        const auto setTarget2Description =
            "SetTarget2 state mismatch: clip=" + std::to_string(bool(clipObject && *clipObject)) +
            " child=" + std::to_string(childNumber) + " root=" +
            std::to_string(rootNumber) + " paused=" + std::to_string(s.paused);
        check(clipObject && *clipObject && otherObject && *otherObject &&
                  childNumber == 42. &&
                  nsr::avmNumber((*otherObject)->get("siblingValue")) == 23. &&
                  rootNumber == 17. && s.paused,
              setTarget2Description.c_str());
        for (const auto [version, expectedPlaying] : {
                 std::pair{6, false}, std::pair{7, true}}) {
            s.open(dir + QString("/avm1-set-target2-undefined-swf%1-demo.swf").arg(version));
            const auto undefinedRootValue = s.avm1GlobalProperty("_root");
            const auto undefinedRoot = std::get_if<nsr::AvmObjectPtr>(&undefinedRootValue);
            const auto undefinedClipValue = undefinedRoot && *undefinedRoot
                                                ? (*undefinedRoot)->get("clip")
                                                : nsr::AvmValue{};
            const auto undefinedClip = std::get_if<nsr::AvmObjectPtr>(&undefinedClipValue);
            // The reference's SetTarget2 on an undefined value resets the target to the
            // base clip only through SWF 6 (`core/src/avm1/activation.rs:2062-2082`), and
            // Stop then stops `target_clip()`; a cleared target leaves Stop inert
            // (`action_stop` warns `Stop: Invalid target` and changes nothing). The placed
            // instance keeps a two-frame timeline so the reference's one-frame placement
            // stop cannot stand in for the `Stop` action in the SWF 7 case.
            check(s.playable && undefinedClip && *undefinedClip &&
                      nsr::avmTruthy((*undefinedClip)->get("playing")) == expectedPlaying,
                  "SetTarget2 undefined target did not follow the SWF 6/7 target reset split");
        }
        s.open(dir + "/sound-info-boundary-demo.swf");
        const auto soundCues = s.movie->timeline.frameSounds.value(0);
        check(soundCues.size() == 1 && soundCues.front().soundId == 7 &&
                  soundCues.front().info.syncStop && soundCues.front().info.syncNoMultiple &&
                  soundCues.front().info.inPoint == 120 &&
                  soundCues.front().info.outPoint == 2400 &&
                  soundCues.front().info.loopCount == 3 &&
                  soundCues.front().info.envelope.size() == 1 &&
                  soundCues.front().info.envelope.front().position44 == 600 &&
                  soundCues.front().info.envelope.front().leftLevel == 0x7fff &&
                  soundCues.front().info.envelope.front().rightLevel == 0x4000 &&
                  s.movie->backgroundFrames.value(0) == QColor(17, 34, 51),
              "StartSound SOUNDINFO fields were lost or shifted the following tag");
        const auto soundInfoEvents = s.takeSoundEvents();
        check(soundInfoEvents.size() == 1 && soundInfoEvents.front().action == "stop" &&
                  soundInfoEvents.front().assetId == 7 && soundInfoEvents.front().hasInPoint &&
                  soundInfoEvents.front().inPoint == 120 && soundInfoEvents.front().hasOutPoint &&
                  soundInfoEvents.front().outPoint == 2400 && soundInfoEvents.front().hasLoops &&
                  soundInfoEvents.front().loopCount == 3 &&
                  soundInfoEvents.front().syncNoMultiple &&
                  soundInfoEvents.front().envelopePositions44 == QVector<uint32_t>{600} &&
                  soundInfoEvents.front().envelopeLeftLevels == QVector<uint16_t>{0x7fff} &&
                  soundInfoEvents.front().envelopeRightLevels == QVector<uint16_t>{0x4000},
              "StartSound SOUNDINFO was not retained on the runtime event");
        s.open(dir + "/sound-info-truncated-boundary-demo.swf");
        check(s.movie->warnings.join(" ").contains("StartSound decode failed") &&
                  s.movie->timeline.frameSounds.value(0).isEmpty() &&
                  s.movie->backgroundFrames.value(0) == QColor(17, 34, 51),
              "Truncated StartSound SOUNDINFO crossed its tag boundary");
        s.open(dir + "/sound-stream-adpcm-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().format == "ADPCM" &&
                  nsr::audioPayload(s.movie->streamSounds.front()).startsWith("RIFF"),
              "Streamed SWF ADPCM was not decoded to a playable WAV payload");
        s.open(dir + "/video-stream-demo.swf");
        check(s.playable && s.movie->videoStreams.value(80).width == 16 &&
                  s.movie->videoStreams.value(80).height == 16 &&
                  s.movie->videoStreams.value(80).smoothing &&
                  s.movie->videoFrames.value(80).size() == 1 &&
                  s.movie->videoFrames.value(80).front() == QByteArray("video-frame-payload") &&
                  !s.movie->warnings.join(" ").contains("Tag 60") &&
                  !s.movie->warnings.join(" ").contains("Tag 61"),
              "DefineVideoStream/VideoFrame metadata was not retained safely");
        s.open(dir + "/import-assets-demo.swf");
        check(s.playable && s.movie->swf.version == 5 &&
                  s.movie->imports.value("local-library.swf").value(81) ==
                                      "ImportedShape" && s.movie->shapes.contains(1) &&
                  !s.movie->warnings.join(" ").contains("Tag 57"),
              "ImportAssets tag 57 count or symbol records shifted later tags");
        s.open(dir + "/import-assets-swf8-ignored-demo.swf");
        check(s.playable && s.movie->swf.version == 8 &&
                  !s.movie->imports.contains("local-library.swf") &&
                  s.movie->shapes.contains(1),
              "SWF 8 accepted the retired ImportAssets tag 57 instead of ignoring it");
        s.open(dir + "/import-assets2-demo.swf");
        check(s.playable && s.movie->imports.value("local-library.swf").value(81) ==
                                      "ImportedShape" && s.movie->shapes.contains(1) &&
                  !s.movie->warnings.join(" ").contains("Tag 71"),
              "ImportAssets2 tag 71 reserved bytes or symbol records were not decoded");
        // The reference logs the failed tag and keeps loading (tag_utils.rs:86-90),
        // so a truncated ImportAssets2 header degrades to a warning, not a rejection.
        bool badImportAssets2Loaded = false;
        try {
            s.open(dir + "/bad-import-assets2-demo.swf");
            badImportAssets2Loaded = s.movie != nullptr;
        } catch (...) {
        }
        check(badImportAssets2Loaded,
              "Truncated ImportAssets2 tag 71 header was rejected instead of degraded like the reference");
        s.open(dir + "/sound-stream-mp3-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().format == "MP3" &&
                  s.movie->streamSounds.front().samples == 1152 &&
                  s.movie->streamSounds.front().streamSampleCount == 1 &&
                  s.movie->streamSounds.front().latencySeek == -3 &&
                  s.movie->streamSounds.front().streamBlocks.size() == 1 &&
                  s.movie->streamSounds.front().streamBlocks.front().sampleCount == 1152 &&
                  s.movie->streamSounds.front().streamBlocks.front().seekSamples == -3 &&
                  s.movie->streamSounds.front().streamBlocks.front().data ==
                      QByteArray::fromHex("fffb906473747265616d") &&
                  s.movie->streamSounds.front().data ==
                      QByteArray::fromHex("fffb906473747265616d") &&
                  nsr::isPlayableSoundFormat(s.movie->streamSounds.front().format) &&
                  nsr::audioPayload(s.movie->streamSounds.front()) ==
                      s.movie->streamSounds.front().data,
              "Non-PCM streamed audio was not preserved for decoder/backend handoff");
        const auto streamEvents = s.takeSoundEvents();
        check(std::any_of(streamEvents.cbegin(), streamEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.stream &&
                                     event.syncNoMultiple && event.streamStartFrame == 0;
                          }),
              "Streamed audio did not request a single active backend voice at its first block");
        s.movie->timeline.labels.insert(0, QStringLiteral("stream-start"));
        check(s.gotoLabel(QStringLiteral("stream-start"), false),
              "A same-frame stop goto on a streamed timeline was rejected");
        const auto stoppedRootStreamEvents = s.takeSoundEvents();
        check(stoppedRootStreamEvents.size() == 1 &&
                  stoppedRootStreamEvents.front().action == "stopStream" &&
                  stoppedRootStreamEvents.front().stream,
              "A stopped root goto did not stop its stream without starting the destination block");
        check(s.gotoLabel(QStringLiteral("stream-start"), true),
              "A same-frame play goto on a streamed timeline was rejected");
        const auto resumedRootStreamEvents = s.takeSoundEvents();
        check(resumedRootStreamEvents.size() == 1 &&
                  resumedRootStreamEvents.front().action == "start" &&
                  resumedRootStreamEvents.front().stream &&
                  resumedRootStreamEvents.front().streamStartFrame == 0,
              "A playing root goto did not restart its destination stream block");
        s.open(dir + "/sound-stream-goto-resume-demo.swf");
        const auto initialGotoStreamEvents = s.takeSoundEvents();
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().streamBlocks.size() == 3 &&
                  initialGotoStreamEvents.size() == 1 &&
                  initialGotoStreamEvents.front().action == "start" &&
                  initialGotoStreamEvents.front().streamStartFrame == 0,
              "Continuous stream did not start at its first block");
        s.advanceFrames(1);
        const auto scriptGotoStreamEvents = s.takeSoundEvents();
        check(scriptGotoStreamEvents.size() == 2 &&
                  scriptGotoStreamEvents.front().action == "stopStream" &&
                  scriptGotoStreamEvents.back().action == "start" &&
                  scriptGotoStreamEvents.back().stream &&
                  scriptGotoStreamEvents.back().streamStartFrame == 2,
              "A SWF-authored root goto did not resume its destination stream block");
        check(s.gotoLabel(QStringLiteral("stream-start"), false),
              "A stop goto before the later stream block was rejected");
        const auto stoppedGotoStreamEvents = s.takeSoundEvents();
        check(stoppedGotoStreamEvents.size() == 1 &&
                  stoppedGotoStreamEvents.front().action == "stopStream",
              "A stopped root goto did not stop the active later stream");
        check(s.gotoLabel(QStringLiteral("stream-resume"), true),
              "A later-block stream resume goto did not resolve its frame label");
        const auto laterBlockResumeEvents = s.takeSoundEvents();
        check(laterBlockResumeEvents.size() == 1 &&
                  laterBlockResumeEvents.front().action == "start" &&
                  laterBlockResumeEvents.front().stream &&
                  laterBlockResumeEvents.front().assetId == 0 &&
                  laterBlockResumeEvents.front().streamStartFrame == 2,
              "A stream seek did not restart from the destination frame's block");
        s.open(dir + "/sound-stream-stop-sounds-resume-demo.swf");
        const auto beforeStopSoundsStreamEvents = s.takeSoundEvents();
        check(beforeStopSoundsStreamEvents.size() == 1 &&
                  beforeStopSoundsStreamEvents.front().action == "start" &&
                  beforeStopSoundsStreamEvents.front().streamStartFrame == 0,
              "StopSounds stream fixture did not start at its first block");
        s.advanceFrames(1);
        const auto stopSoundsStreamEvents = s.takeSoundEvents();
        check(std::any_of(stopSoundsStreamEvents.cbegin(), stopSoundsStreamEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "stopAll";
                          }),
              "StopSounds fixture did not stop the active stream");
        s.advanceFrames(1);
        const auto afterStopSoundsStreamEvents = s.takeSoundEvents();
        check(afterStopSoundsStreamEvents.size() == 1 &&
                  afterStopSoundsStreamEvents.front().action == "start" &&
                  afterStopSoundsStreamEvents.front().stream &&
                  afterStopSoundsStreamEvents.front().streamStartFrame == 2,
              "A later SoundStreamBlock did not resume after StopSounds");
        s.open(dir + "/sound-stream-mp3-delayed-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().firstStreamBlockFrame == 3 &&
                  s.takeSoundEvents().empty(),
              "Streamed audio started at its header instead of the first block frame");
        s.advanceFrames(2);
        check(s.takeSoundEvents().empty(),
              "Delayed streamed audio started before its first SoundStreamBlock");
        s.advanceFrames(1);
        const auto delayedStreamEvents = s.takeSoundEvents();
        check(delayedStreamEvents.size() == 1 && delayedStreamEvents.front().stream &&
                  delayedStreamEvents.front().action == "start" &&
                  delayedStreamEvents.front().syncNoMultiple &&
                  delayedStreamEvents.front().streamStartFrame == 3,
              "Delayed streamed audio did not start when its first block frame was entered");
        s.open(dir + "/sound-stream-mp3-delayed-sprite-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().firstStreamBlockFrame == 3 &&
                  s.takeSoundEvents().empty(),
              "Sprite streamed audio started at its header instead of its first block frame");
        s.advanceFrames(2);
        check(s.takeSoundEvents().empty(),
              "Sprite streamed audio started before its first SoundStreamBlock");
        s.advanceFrames(1);
        const auto delayedSpriteStreamEvents = s.takeSoundEvents();
        check(delayedSpriteStreamEvents.size() == 1 &&
                  delayedSpriteStreamEvents.front().stream &&
                  delayedSpriteStreamEvents.front().action == "start" &&
                  delayedSpriteStreamEvents.front().syncNoMultiple &&
                  delayedSpriteStreamEvents.front().streamStartFrame == 3,
              "Sprite streamed audio did not start when its first block frame was entered");
        s.open(dir + "/sound-stream-removed-sprite-demo.swf");
        const auto removedSpriteStartEvents = s.takeSoundEvents();
        check(std::any_of(removedSpriteStartEvents.cbegin(), removedSpriteStartEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.stream;
                          }),
              "A placed sprite's first streamed block did not start");
        s.advanceFrames(1);
        const auto removedSpriteStopEvents = s.takeSoundEvents();
        check(removedSpriteStopEvents.size() == 1 &&
                  removedSpriteStopEvents.front().action == "stopStream" &&
                  removedSpriteStopEvents.front().stream,
              "Removing a streaming sprite did not stop its active stream");
        s.open(dir + "/sound-stream-mp3-buffered-gap-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 2 &&
                  s.movie->streamSounds[0].firstStreamBlockFrame == 0 &&
                  s.movie->streamSounds[1].firstStreamBlockFrame == 4 &&
                  s.movie->streamSounds[0].streamBlocks.size() == 2 &&
                  s.movie->streamSounds[1].streamBlocks.size() == 1 &&
                  s.movie->streamSounds[0].data ==
                      QByteArray::fromHex("fffb90646669727374fffb9064627269646765") &&
                  s.movie->streamSounds[1].data ==
                      QByteArray::fromHex("fffb906472657374617274"),
              "MP3 stream segments did not honor sample-buffered gaps and restarts");
        const auto bufferedStreamStartEvents = s.takeSoundEvents();
        check(bufferedStreamStartEvents.size() == 1 &&
                  bufferedStreamStartEvents.front().stream &&
                  bufferedStreamStartEvents.front().assetId == 0 &&
                  bufferedStreamStartEvents.front().streamStartFrame == 0,
              "The first MP3 stream segment did not start on its first block frame");
        s.advanceFrames(2);
        check(s.takeSoundEvents().empty(),
              "An MP3 one-frame gap restarted despite sufficient buffered samples");
        s.advanceFrames(1);
        check(s.takeSoundEvents().empty(),
              "An MP3 underflow gap unexpectedly stopped already queued stream audio");
        s.advanceFrames(1);
        const auto restartedStreamEvents = s.takeSoundEvents();
        check(restartedStreamEvents.size() == 1 && restartedStreamEvents.front().stream &&
                  restartedStreamEvents.front().assetId == 1 &&
                  restartedStreamEvents.front().streamStartFrame == 4,
              "An MP3 stream did not restart after the sample buffer underflowed");
        s.open(dir + "/sound-stream-adpcm-gap-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 2 &&
                  s.movie->streamSounds[0].firstStreamBlockFrame == 0 &&
                  s.movie->streamSounds[1].firstStreamBlockFrame == 2 &&
                  s.movie->streamSounds[0].data == QByteArray::fromHex("00000000") &&
                  s.movie->streamSounds[1].data == QByteArray::fromHex("11223344"),
              "ADPCM stream segments did not end and restart across an empty frame");
        const auto firstAdpcmStreamEvents = s.takeSoundEvents();
        check(firstAdpcmStreamEvents.size() == 1 && firstAdpcmStreamEvents.front().stream &&
                  firstAdpcmStreamEvents.front().assetId == 0 &&
                  firstAdpcmStreamEvents.front().streamStartFrame == 0,
              "The first ADPCM stream segment did not start on its first block frame");
        s.advanceFrames(1);
        check(s.takeSoundEvents().empty(),
              "An empty ADPCM frame unexpectedly queued a stream stop");
        s.advanceFrames(1);
        const auto restartedAdpcmStreamEvents = s.takeSoundEvents();
        check(restartedAdpcmStreamEvents.size() == 1 &&
                  restartedAdpcmStreamEvents.front().stream &&
                  restartedAdpcmStreamEvents.front().assetId == 1 &&
                  restartedAdpcmStreamEvents.front().streamStartFrame == 2,
              "An ADPCM stream did not restart on the block after an empty frame");
        // The reference logs the failed SoundStreamHead tag and keeps loading
        // (tag_utils.rs:86-90), so the truncated head degrades to a warning.
        bool truncatedMp3HeadLoaded = false;
        try {
            s.open(dir + "/sound-stream-mp3-truncated-head-demo.swf");
            truncatedMp3HeadLoaded = s.movie != nullptr;
        } catch (const std::exception &) {
        }
        check(truncatedMp3HeadLoaded,
              "Truncated MP3 SoundStreamHead latency seek was rejected instead of degraded like the reference");
        nsr::AvmSession soundStateSession;
        soundStateSession.open(dir + "/sound-timeline-demo.swf");
        soundStateSession.pause();
        const auto soundStatePath = tmp.path() + "/timeline-sound.nsstate";
        soundStateSession.save(soundStatePath);
        nsr::AvmSession soundStateRestored;
        soundStateRestored.restore(soundStatePath);
        const auto restoredSoundEvents = soundStateRestored.takeSoundEvents();
        check(std::any_of(restoredSoundEvents.cbegin(), restoredSoundEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.assetId == 7;
                          }),
              "Pending timeline sound event was not restored");
        s.open(dir + "/avm1-add2-demo.swf");
        const auto avm1NumericSum = s.avm1GlobalProperty("numericSum");
        const auto avm1StringSum = s.avm1GlobalProperty("stringSum");
        const auto avm1MixedSum = s.avm1GlobalProperty("mixedSum");
        check(s.playable && std::get_if<double>(&avm1NumericSum) &&
                  std::get<double>(avm1NumericSum) == 13. &&
                  std::get_if<QString>(&avm1StringSum) &&
                  std::get<QString>(avm1StringSum) == "leftright" &&
                  std::get_if<QString>(&avm1MixedSum) &&
                  std::get<QString>(avm1MixedSum) == "score=12",
              "AVM1 ActionAdd2 did not preserve numeric addition and left-to-right concatenation");
        s.open(dir + "/avm1-delete2-swf3-compat-demo.swf");
        const auto deleteResult = s.avm1GlobalProperty("deleteResult");
        const auto deleteTarget = s.avm1GlobalProperty("deleteTarget");
        const auto afterDeleteUnderflow = s.avm1GlobalProperty("afterDeleteUnderflow");
        const auto deleteActions = nsr::Movie::decodeActionRecords(
            s.movie->timeline.frameScripts.value(0).front(), s.movie->swf.version);
        const auto deleteAction = std::find_if(deleteActions.cbegin(), deleteActions.cend(),
                                               [](const nsr::ActionRecord &record) {
                                                   return record.opcode == 0x3b;
                                               });
        check(deleteAction != deleteActions.cend() && deleteAction->schemaDefined &&
                  deleteAction->available &&
                  deleteAction->validation == nsr::Avm1RecordValidation::Valid,
              "SWF3 Delete2 was not admitted by the compatibility action catalog");
        check(std::next(deleteAction) != deleteActions.cend() &&
                  std::next(deleteAction)->opcode == 0x1d &&
                  std::next(deleteAction)->offset == deleteAction->offset + 1,
              "SWF3 Delete2 changed the next-action boundary");
        check(s.playable, "SWF3 Delete2 fixture did not remain playable");
        check(std::get_if<bool>(&deleteResult) && std::get<bool>(deleteResult),
              "SWF3 Delete2 did not return true after deleting a defined variable");
        check(std::holds_alternative<std::monostate>(deleteTarget),
              "SWF3 Delete2 left the deleted variable defined");
        check(std::get_if<double>(&afterDeleteUnderflow) &&
                  std::get<double>(afterDeleteUnderflow) == 1.,
              "SWF3 Delete2 underflow stopped the action block instead of using undefined");
        s.open(dir + "/avm1-string-add-demo.swf");
        const auto avm1StringAdd = s.avm1GlobalProperty("stringAddResult");
        check(std::get_if<QString>(&avm1StringAdd) &&
                  std::get<QString>(avm1StringAdd) == "leftright",
              "AVM1 ActionStringAdd did not concatenate stack strings in operand order");
        s.open(dir + "/avm1-bitwise-demo.swf");
        const auto bitAndResult = s.avm1GlobalProperty("andResult");
        const auto bitXorResult = s.avm1GlobalProperty("xorResult");
        const auto coercedAnd = s.avm1GlobalProperty("coercedAnd");
        const auto bitwiseBlocks = s.movie->timeline.frameScripts.value(0);
        const auto bitwiseRecords = bitwiseBlocks.isEmpty()
                                        ? QVector<nsr::ActionRecord>{}
                                        : nsr::Movie::decodeActionRecords(
                                              bitwiseBlocks.front(), s.movie->swf.version);
        bool bitwiseBoundariesValid = true;
        for (qsizetype recordIndex = 0; recordIndex < bitwiseRecords.size(); ++recordIndex) {
            const auto &record = bitwiseRecords[recordIndex];
            if (record.opcode != 0x60 && record.opcode != 0x62)
                continue;
            bitwiseBoundariesValid = bitwiseBoundariesValid && record.payload.isEmpty() &&
                                     recordIndex + 1 < bitwiseRecords.size() &&
                                     bitwiseRecords[recordIndex + 1].opcode == 0x1d &&
                                     bitwiseRecords[recordIndex + 1].offset == record.offset + 1;
        }
        check(s.playable && std::get_if<double>(&bitAndResult) &&
                  std::get<double>(bitAndResult) == 0x12345678 &&
                  std::get_if<double>(&bitXorResult) &&
                  std::get<double>(bitXorResult) == -252645136. &&
                  std::get_if<double>(&coercedAnd) &&
                  std::get<double>(coercedAnd) == 4. && bitwiseBoundariesValid,
              "AVM1 BitAnd/BitXor conversion, result, or one-byte record boundary was wrong");
        check(nsr::avmNumber(s.avm1GlobalProperty("bitOrResult")) == 7. &&
                  nsr::avmNumber(s.avm1GlobalProperty("leftShift")) == 2. &&
                  nsr::avmNumber(s.avm1GlobalProperty("signedShift")) == -2. &&
                  nsr::avmNumber(s.avm1GlobalProperty("unsignedShift")) == 1073741822.,
              "AVM1 bitwise shifts and OR must use 32-bit integer wrapping");
        {
            QStringList traceMessages;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&traceMessages](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
            });
            s.open(dir + "/avm1-trace-demo.swf");
            logger.setSink({});
            const auto traceResult = s.avm1GlobalProperty("traceAfter");
            const auto traceBlocks = s.movie->timeline.frameScripts.value(0);
            const auto traceRecords = traceBlocks.isEmpty()
                                          ? QVector<nsr::ActionRecord>{}
                                          : nsr::Movie::decodeActionRecords(
                                                traceBlocks.front(), s.movie->swf.version);
            const auto trace = std::find_if(traceRecords.cbegin(), traceRecords.cend(),
                                            [](const nsr::ActionRecord &record) {
                                                return record.opcode == 0x26;
                                            });
            bool traceLogMatches = true;
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
            traceLogMatches = traceMessages == QStringList{QStringLiteral("trace-payload")};
#endif
            check(s.playable && std::get_if<double>(&traceResult) &&
                      std::get<double>(traceResult) == 42. &&
                      traceLogMatches &&
                      trace != traceRecords.cend() && trace->payload.isEmpty() &&
                      std::next(trace) != traceRecords.cend() &&
                      std::next(trace)->offset == trace->offset + 1,
                  "AVM1 Trace did not consume its stack value, preserve its one-byte boundary, and continue");
        }
        {
            QStringList traceMessages;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&traceMessages](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
            });
            s.open(dir + "/ruffle-import/issue_9885/test.swf");
            s.advance(1.0 / 24.0);
            logger.setSink({});
            bool buttonTraceMatches = true;
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
            buttonTraceMatches = traceMessages == QStringList{QStringLiteral("foo"),
                                                              QStringLiteral("foo")};
#endif
            check(buttonTraceMatches,
                  "AVM1 sprite placed in an active DefineButton2 state did not run its frame-1 action");
        }
        {
            QStringList traceMessages;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&traceMessages](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
            });
            s.open(dir + "/ruffle-import/button_v5/test.swf");
            logger.setSink({});
            bool buttonStatePropertiesMatch = true;
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
            buttonStatePropertiesMatch = traceMessages == QStringList{
                QStringLiteral("this:"),
                QStringLiteral("_level0.instance1.instance2"),
                QStringLiteral("_x:"), QStringLiteral("71"), QString{},
                QStringLiteral("_parent:"), QStringLiteral("_level0"),
                QStringLiteral("_parent._x:"), QStringLiteral("0"),
                QStringLiteral("typeof _parent:"), QStringLiteral("movieclip"),
                QStringLiteral("_parent.instance2:"), QStringLiteral("undefined"),
                QString{}, QStringLiteral("_root.instance1:"), QStringLiteral("_level0"),
                QStringLiteral("_root.instance1.instance2:"), QStringLiteral("undefined")};
#endif
            check(buttonStatePropertiesMatch,
                  "DefineButton2 sprite child did not expose its record transform and parent clip");
        }
        {
            QStringList traceMessages;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&traceMessages](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
            });
            s.open(dir + "/ruffle-import/focusrect_property_swf5/test.swf");
            s.advance(2.0 / 12.0);
            logger.setSink({});
            bool focusRectLoadMatches = true;
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
            focusRectLoadMatches = !s.paused &&
                                   traceMessages.endsWith(QStringLiteral("After load movie: 0"));
#endif
            check(focusRectLoadMatches,
                  "SWF 5 root loadMovie did not preserve _focusrect for the loaded movie");
        }
        s.open(dir + "/avm1-undefined-add2-swf6-demo.swf");
        const auto swf6UndefinedAdd = s.avm1GlobalProperty("undefinedAdd");
        s.open(dir + "/avm1-undefined-add2-swf7-demo.swf");
        const auto swf7UndefinedAdd = s.avm1GlobalProperty("undefinedAdd");
        check(std::get_if<double>(&swf6UndefinedAdd) &&
                  std::get<double>(swf6UndefinedAdd) == 5. &&
                  std::get_if<double>(&swf7UndefinedAdd) &&
                  std::isnan(std::get<double>(swf7UndefinedAdd)),
              "AVM1 ActionAdd2 did not apply the SWF 7 undefined-to-number behavior change");
        {
            const auto legacyEquals4 = nsr::avm1vm::evaluateBinary(
                nsr::lowerAvm1Action(0x13, 4, 0), std::monostate{}, QStringLiteral(""));
            const auto legacyAdd4 = nsr::avm1vm::evaluateBinary(
                nsr::lowerAvm1Action(0x21, 4, 0), std::monostate{}, QStringLiteral("x"));
            const auto modernAdd7 = nsr::avm1vm::evaluateBinary(
                nsr::lowerAvm1Action(0x21, 7, 0), std::monostate{}, QStringLiteral("x"));
            const auto legacyBoolLength4 = nsr::avm1vm::evaluateUnary(
                nsr::lowerAvm1Action(0x14, 4, 0), true,
                [](const nsr::AvmObjectPtr &) { return false; });
            const auto modernBoolLength5 = nsr::avm1vm::evaluateUnary(
                nsr::lowerAvm1Action(0x14, 5, 0), true,
                [](const nsr::AvmObjectPtr &) { return false; });
            check(nsr::avm1vm::strictEquals(legacyEquals4, true) &&
                  std::get_if<QString>(&legacyAdd4) &&
                  std::get<QString>(legacyAdd4) == QStringLiteral("x") &&
                  std::get_if<QString>(&modernAdd7) &&
                  std::get<QString>(modernAdd7) == QStringLiteral("undefinedx") &&
                  std::get_if<double>(&legacyBoolLength4) &&
                  std::get<double>(legacyBoolLength4) == 1. &&
                  std::get_if<double>(&modernBoolLength5) &&
                  std::get<double>(modernBoolLength5) == 4.,
              "AVM1 legacy string coercion did not follow the SWF version gate");
        }
        s.open(dir + "/avm1-arithmetic-demo.swf");
        const auto avm1Add = s.avm1GlobalProperty("addValue");
        const auto avm1Subtract = s.avm1GlobalProperty("subtractValue");
        const auto avm1Multiply = s.avm1GlobalProperty("multiplyValue");
        const auto avm1Divide = s.avm1GlobalProperty("divideValue");
        check(s.playable && std::get_if<double>(&avm1Add) &&
                  std::get<double>(avm1Add) == 15. &&
                  std::get_if<double>(&avm1Subtract) &&
                  std::get<double>(avm1Subtract) == 17. &&
                  std::get_if<double>(&avm1Multiply) &&
                  std::get<double>(avm1Multiply) == 42. &&
                  std::get_if<double>(&avm1Divide) &&
                  std::get<double>(avm1Divide) == 5.,
              "AVM1 numeric arithmetic opcode cluster did not preserve operations and stack order");
        s.open(dir + "/avm1-with-literals-demo.swf");
        const auto avm1ArrayObject = s.avm1GlobalProperty("arrayValue");
        const auto avm1ArrayElement = s.avm1GlobalProperty("arrayElement");
        const auto avm1InsideWith = s.avm1GlobalProperty("insideWith");
        const auto avm1OutsideWith = s.avm1GlobalProperty("outsideWith");
        check(s.playable, "AVM1 literals fixture did not load as playable");
        const auto avm1ArrayElementType = [&avm1ArrayElement]() {
            if (const auto value = std::get_if<double>(&avm1ArrayElement))
                return std::string("number ") + std::to_string(*value);
            if (const auto value = std::get_if<QString>(&avm1ArrayElement))
                return std::string("string ") + value->toStdString();
            if (std::get_if<nsr::AvmObjectPtr>(&avm1ArrayElement))
                return std::string("object");
            if (std::holds_alternative<std::nullptr_t>(avm1ArrayElement))
                return std::string("null");
            return std::string("undefined/other");
        }();
        const auto arrayObject = std::get_if<nsr::AvmObjectPtr>(&avm1ArrayObject);
        check(arrayObject && *arrayObject,
              "AVM1 InitArray did not assign its newly initialized object");
        const auto avm1ArrayFirst = (*arrayObject)->get(QStringLiteral("0"));
        check(std::get_if<double>(&avm1ArrayFirst) &&
                  std::get<double>(avm1ArrayFirst) == 6.,
              "AVM1 InitArray did not place the leftmost literal at index zero");
        const auto avm1ArrayElementError =
            std::string("AVM1 InitArray member lookup did not produce a number: ") +
            avm1ArrayElementType;
        check(std::get_if<double>(&avm1ArrayElement), avm1ArrayElementError.c_str());
        check(std::get<double>(avm1ArrayElement) == 6.,
              "AVM1 InitArray did not preserve element order through member lookup");
        check(std::get_if<double>(&avm1InsideWith) &&
                  std::get<double>(avm1InsideWith) == 17. &&
                  std::get_if<double>(&avm1OutsideWith) &&
                  std::get<double>(avm1OutsideWith) == 23.,
              "AVM1 With did not share its stack and scope with the enclosing action block");
        const auto sharedStackProgram = nsr::Movie::decodeActionRecords(
            QByteArray::fromHex("4c4d17"), 6);
        const auto avm1AddInstruction = nsr::lowerAvm1Action(0x0a, 3, 4);
        const auto avm1NotInstruction = nsr::lowerAvm1Action(0x12, 3, 8);
        const auto avm1StringAddInstruction = nsr::lowerAvm1Action(0x21, 4, 12);
        const auto avm1Less2Instruction = nsr::lowerAvm1Action(0x48, 6, 16);
        const bool avm1ValueOperationsLowered =
            avm1AddInstruction.opcode == nsr::VmOpcode::BinaryOperation &&
            avm1AddInstruction.source == nsr::VmSource::Avm1 &&
            avm1AddInstruction.sourceVersion == 3 &&
            avm1NotInstruction.opcode == nsr::VmOpcode::UnaryOperation &&
            avm1StringAddInstruction.opcode == nsr::VmOpcode::BinaryOperation &&
            avm1Less2Instruction.opcode == nsr::VmOpcode::BinaryOperation &&
            avm1Less2Instruction.sourceOffset == 16;
        bool allAvm1ValueOpsLowered = avm1ValueOperationsLowered;
        for (const auto opcode : {uint8_t(0x0a), uint8_t(0x0b), uint8_t(0x0c),
                                  uint8_t(0x0d), uint8_t(0x0e), uint8_t(0x0f),
                                  uint8_t(0x10), uint8_t(0x11), uint8_t(0x13),
                                  uint8_t(0x21), uint8_t(0x29), uint8_t(0x3f),
                                  uint8_t(0x47), uint8_t(0x48), uint8_t(0x49),
                                  uint8_t(0x60), uint8_t(0x62), uint8_t(0x66),
                                  uint8_t(0x67), uint8_t(0x68)})
            allAvm1ValueOpsLowered = allAvm1ValueOpsLowered &&
                                     nsr::lowerAvm1Action(opcode, 6, 20).opcode ==
                                         nsr::VmOpcode::BinaryOperation;
        for (const auto opcode : {uint8_t(0x12), uint8_t(0x4a), uint8_t(0x4b),
                                  uint8_t(0x50), uint8_t(0x51)})
            allAvm1ValueOpsLowered = allAvm1ValueOpsLowered &&
                                     nsr::lowerAvm1Action(opcode, 6, 20).opcode ==
                                         nsr::VmOpcode::UnaryOperation;
        nsr::Movie avm1ProgramCacheMovie;
        const auto cachedActions = QByteArray::fromHex("960f00006869000501072a0000000402080100");
        const auto cachedProgram = avm1ProgramCacheMovie.avm1Program(cachedActions, 6);
        const auto reusedProgram = avm1ProgramCacheMovie.avm1Program(cachedActions, 6);
        const auto otherVersionProgram = avm1ProgramCacheMovie.avm1Program(cachedActions, 7);
        check(cachedProgram == reusedProgram && cachedProgram != otherVersionProgram &&
                  cachedProgram->sourceBytes == cachedActions &&
                  otherVersionProgram->swfVersion == 7,
              "AVM1 program cache lost exact bytecode or SWF-version identity");
        nsr::Movie boundedAvm1ProgramCacheMovie;
        const auto makeCacheLimitActions = [](int index) {
            QByteArray payload;
            payload.append(char(0));
            payload.append(QByteArray::number(index));
            payload.append(char(0));
            QByteArray actions;
            actions.append(char(0x96));
            actions.append(char(payload.size() & 0xff));
            actions.append(char((payload.size() >> 8) & 0xff));
            actions.append(payload);
            actions.append(char(0));
            return actions;
        };
        int nextCacheLimitIndex = 0;
        while (boundedAvm1ProgramCacheMovie.avm1Programs.size() < 4096 &&
               nextCacheLimitIndex < 10000) {
            boundedAvm1ProgramCacheMovie.avm1Program(
                makeCacheLimitActions(nextCacheLimitIndex++), 6);
        }
        const auto overflowCacheActions = makeCacheLimitActions(nextCacheLimitIndex);
        const auto uncachedOverflowProgram =
            boundedAvm1ProgramCacheMovie.avm1Program(overflowCacheActions, 6);
        const auto repeatedOverflowProgram =
            boundedAvm1ProgramCacheMovie.avm1Program(overflowCacheActions, 6);
        check(boundedAvm1ProgramCacheMovie.avm1Programs.size() == 4096 &&
                  uncachedOverflowProgram != repeatedOverflowProgram &&
                  uncachedOverflowProgram->sourceBytes.isEmpty() &&
                  boundedAvm1ProgramCacheMovie.avm1Programs.size() == 4096,
              "AVM1 program cache exceeded its entry bound or retained an overflow program");
        nsr::Movie byteBoundedAvm1ProgramCacheMovie;
        const auto makeLargeCacheActions = [](int index) {
            auto value = QByteArray::number(index);
            value.append(QByteArray(4094 - value.size(), 'x'));
            QByteArray payload;
            payload.append(char(0));
            payload.append(value);
            payload.append(char(0));
            QByteArray actions;
            actions.append(char(0x96));
            actions.append(char(payload.size() & 0xff));
            actions.append(char((payload.size() >> 8) & 0xff));
            actions.append(payload);
            actions.append(char(0));
            return actions;
        };
        QByteArray byteOverflowActions;
        std::shared_ptr<const nsr::Avm1Program> byteOverflowProgram;
        int largeCacheIndex = 0;
        while (largeCacheIndex < 10000 && !byteOverflowProgram) {
            auto actions = makeLargeCacheActions(largeCacheIndex++);
            const auto retainedBytesBefore = byteBoundedAvm1ProgramCacheMovie
                                                 .avm1ProgramCacheBytes;
            auto program = byteBoundedAvm1ProgramCacheMovie.avm1Program(actions, 6);
            if (byteBoundedAvm1ProgramCacheMovie.avm1ProgramCacheBytes ==
                retainedBytesBefore) {
                byteOverflowActions = std::move(actions);
                byteOverflowProgram = std::move(program);
            }
        }
        const auto repeatedByteOverflowProgram =
            byteBoundedAvm1ProgramCacheMovie.avm1Program(byteOverflowActions, 6);
        check(byteOverflowProgram &&
                  byteBoundedAvm1ProgramCacheMovie.avm1ProgramCacheBytes >
                      8 * 1024 * 1024 &&
                  byteBoundedAvm1ProgramCacheMovie.avm1ProgramCacheBytes <=
                      16 * 1024 * 1024 &&
                  byteOverflowProgram != repeatedByteOverflowProgram &&
                  byteOverflowProgram->sourceBytes.isEmpty(),
              "AVM1 program cache exceeded its byte bound or retained an overflow program");
        const auto compiledPushProgram = nsr::Movie::decodeActionRecords(
            cachedActions, 6);
        const auto compiledJumpProgram = nsr::Movie::decodeActionRecords(
            QByteArray::fromHex("990200000006"), 6);
        size_t resolvedJumpIndex = 0;
        const auto resolvedJumpResult = compiledJumpProgram.size() == 2
            ? nsr::applyVmBranchTarget(compiledJumpProgram[0].vmInstruction,
                                       size_t(compiledJumpProgram.size()), resolvedJumpIndex)
            : nsr::VmBranchResult::Invalid;
        auto invalidJumpInstruction = compiledJumpProgram.isEmpty()
                                          ? nsr::VmInstruction{}
                                          : compiledJumpProgram[0].vmInstruction;
        invalidJumpInstruction.branchTargetIndex =
            std::numeric_limits<uint32_t>::max();
        size_t invalidJumpIndex = 7;
        const auto invalidJumpResult = nsr::applyVmBranchTarget(
            invalidJumpInstruction, size_t(compiledJumpProgram.size()), invalidJumpIndex);
        auto endJumpInstruction = invalidJumpInstruction;
        endJumpInstruction.branchTarget = nsr::VmBranchTarget::End;
        size_t endJumpIndex = 0;
        const auto endJumpResult = nsr::applyVmBranchTarget(
            endJumpInstruction, size_t(compiledJumpProgram.size()), endJumpIndex);
        std::vector<nsr::AvmValue> binaryOperandStack{7., 2.};
        const auto binaryOperandResult = nsr::executeVmBinaryOperation(
            [&binaryOperandStack]() -> nsr::AvmValue {
                auto value = std::move(binaryOperandStack.back());
                binaryOperandStack.pop_back();
                return value;
            },
            [](nsr::AvmValue left, nsr::AvmValue right) -> nsr::AvmValue {
                return nsr::avmNumber(left) * 10. + nsr::avmNumber(right);
            });
        std::vector<nsr::AvmValue> unaryOperandStack{3.};
        const auto unaryOperandResult = nsr::executeVmUnaryOperation(
            [&unaryOperandStack]() -> nsr::AvmValue {
                auto value = std::move(unaryOperandStack.back());
                unaryOperandStack.pop_back();
                return value;
            },
            [](nsr::AvmValue value) -> nsr::AvmValue {
                return nsr::avmNumber(value) * 2.;
            });
        std::vector<nsr::AvmValue> canonicalBinaryStack{9., 4.};
        const auto canonicalBinaryInstruction = nsr::lowerAbcInstruction(0xa1, 24);
        const auto canonicalBinaryExecuted = nsr::executeVmValueOperation(
            canonicalBinaryInstruction, canonicalBinaryStack,
            [&canonicalBinaryStack]() -> nsr::AvmValue {
                auto value = std::move(canonicalBinaryStack.back());
                canonicalBinaryStack.pop_back();
                return value;
            },
            [](const nsr::VmInstruction &, nsr::AvmValue value) { return value; },
            [](const nsr::VmInstruction &instruction, nsr::AvmValue left,
               nsr::AvmValue right) -> nsr::AvmValue {
                if (instruction.sourceOpcode == 0xa1)
                    return nsr::avmNumber(left) - nsr::avmNumber(right);
                return std::monostate{};
            });
        std::vector<nsr::AvmValue> canonicalUnaryStack{3.};
        const auto canonicalUnaryInstruction = nsr::lowerAbcInstruction(0x90, 28);
        const auto canonicalUnaryExecuted = nsr::executeVmValueOperation(
            canonicalUnaryInstruction, canonicalUnaryStack,
            [&canonicalUnaryStack]() -> nsr::AvmValue {
                auto value = std::move(canonicalUnaryStack.back());
                canonicalUnaryStack.pop_back();
                return value;
            },
            [](const nsr::VmInstruction &instruction,
               nsr::AvmValue value) -> nsr::AvmValue {
                return instruction.sourceOpcode == 0x90
                           ? nsr::AvmValue(-nsr::avmNumber(value))
                           : std::move(value);
            },
            [](const nsr::VmInstruction &, nsr::AvmValue left,
               nsr::AvmValue) { return left; });
        std::vector<nsr::AvmValue> sharedStack{1., 2.};
        std::vector<nsr::AvmValue> pushRegisters(3);
        pushRegisters[2] = 84.;
        const std::vector<QString> pushConstants{QStringLiteral("zero"),
                                                  QStringLiteral("one")};
        QHash<QString, nsr::AvmValue> vmAvm1Variables;
        vmAvm1Variables.insert(QStringLiteral("score"), 12.);
        auto vmAvm1MemberObject = std::make_shared<nsr::AvmObject>();
        vmAvm1MemberObject->set(QStringLiteral("health"), 3.);
        bool vmJumpCallback = false;
        bool vmConditionalCallback = false;
        const auto dispatchVmInstruction =
            [&](const nsr::VmInstruction &instruction,
                std::vector<nsr::AvmValue> &stack) {
                return nsr::executeVmInstruction(
                    instruction, stack,
                    [&pushRegisters](uint16_t index) -> std::optional<nsr::AvmValue> {
                        return index < pushRegisters.size()
                                   ? std::optional<nsr::AvmValue>(pushRegisters[index])
                                   : std::nullopt;
                    },
                    [&pushConstants](uint16_t index) -> std::optional<nsr::AvmValue> {
                        return size_t(index) < pushConstants.size()
                                   ? std::optional<nsr::AvmValue>(pushConstants[index])
                                   : std::nullopt;
                    },
                    [&vmJumpCallback](const nsr::VmInstruction &) {
                        vmJumpCallback = true;
                        return true;
                    },
                    [&vmConditionalCallback](const nsr::VmInstruction &) {
                        vmConditionalCallback = true;
                        return true;
                    },
                    [](nsr::VmOpcode) {},
                    [](const nsr::VmInstruction &) { return false; },
                    [&](const nsr::VmInstruction &initializer) {
                        auto popValue = [&]() {
                            auto value = std::move(stack.back());
                            stack.pop_back();
                            return value;
                        };
                        if (nsr::avm1vm::executeRegisterOperation(
                                initializer, stack, pushRegisters))
                            return true;
                        if (nsr::avm1vm::executeMemberOperation(
                                initializer, stack, popValue,
                                [](nsr::AvmValue target, const QString &name) {
                                    if (const auto object =
                                            std::get_if<nsr::AvmObjectPtr>(&target);
                                        object && *object)
                                        return (*object)->get(name);
                                    return nsr::AvmValue(std::monostate{});
                                },
                                [](nsr::AvmValue target, const QString &name,
                                   nsr::AvmValue value) {
                                    if (const auto object =
                                            std::get_if<nsr::AvmObjectPtr>(&target);
                                        object && *object)
                                        (*object)->set(name, std::move(value));
                                }))
                            return true;
                        if (nsr::avm1vm::executeVariableOperation(
                                initializer, stack, popValue,
                                [&vmAvm1Variables](const QString &name) {
                                    return vmAvm1Variables.value(name);
                                },
                                [&vmAvm1Variables](const QString &name,
                                                   const nsr::AvmValue &value) {
                                    vmAvm1Variables.insert(name, value);
                                }))
                            return true;
                        return nsr::avm1vm::executeLiteralInitializer(
                            initializer, stack, popValue,
                            [](nsr::AvmValue countValue)
                                -> std::optional<uint32_t> {
                                const auto value = nsr::avmNumber(countValue);
                                if (!std::isfinite(value) || value < 0. ||
                                    value > 4096.)
                                    return std::nullopt;
                                return uint32_t(std::trunc(value));
                            },
                            [] { throw std::runtime_error("initializer underflow"); },
                            [](const nsr::VmInstruction &) {
                                return std::make_shared<nsr::AvmObject>();
                            },
                            [](const nsr::AvmObjectPtr &object, uint32_t index,
                               nsr::AvmValue value) {
                                object->set(QString::number(index), std::move(value));
                            },
                            [](const nsr::AvmObjectPtr &object, uint32_t,
                               nsr::AvmValue name, nsr::AvmValue value) {
                                object->set(nsr::avmString(name), std::move(value));
                            },
                            [](nsr::AvmObjectPtr object, uint32_t count,
                               bool isArray) {
                                if (isArray)
                                    object->set(QStringLiteral("length"),
                                                double(count));
                                return nsr::AvmValue(std::move(object));
                            });
                    });
            };
        std::vector<nsr::AvmValue> loweredPushStack;
        bool loweredPushExecuted = false;
        if (compiledPushProgram.size() == 1) {
            loweredPushExecuted = dispatchVmInstruction(
                compiledPushProgram[0].vmInstruction, loweredPushStack) ==
                                  nsr::VmExecutionResult::Executed;
        }
        bool sharedSwap = false, sharedDuplicate = false, sharedPop = false;
        if (sharedStackProgram.size() == 3) {
            sharedSwap = dispatchVmInstruction(
                             sharedStackProgram[1].vmInstruction, sharedStack) ==
                         nsr::VmExecutionResult::Executed;
            sharedDuplicate = dispatchVmInstruction(
                                  sharedStackProgram[0].vmInstruction, sharedStack) ==
                              nsr::VmExecutionResult::Executed;
            sharedPop = dispatchVmInstruction(
                            sharedStackProgram[2].vmInstruction, sharedStack) ==
                        nsr::VmExecutionResult::Executed;
        }
        std::vector<nsr::AvmValue> branchDispatchStack;
        const auto vmJumpResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x99, 6, 0), branchDispatchStack);
        const auto vmConditionalResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x9d, 6, 3), branchDispatchStack);
        std::vector<nsr::AvmValue> returnValueStack{
            10., 99., QStringLiteral("returned")};
        const auto returnValueResult = dispatchVmInstruction(
            nsr::lowerAbcInstruction(0x48, 24), returnValueStack);
        std::vector<nsr::AvmValue> returnVoidStack{10., QStringLiteral("discarded")};
        const auto returnVoidResult = dispatchVmInstruction(
            nsr::lowerAbcInstruction(0x47, 25), returnVoidStack);
        std::vector<nsr::AvmValue> emptyReturnValueStack;
        bool returnUnderflowReported = false;
        const auto emptyReturnValueResult = nsr::executeVmInstruction(
            nsr::lowerAvm1Action(0x3e, 6, 26), emptyReturnValueStack,
            [](uint16_t) -> std::optional<nsr::AvmValue> { return std::nullopt; },
            [](uint16_t) -> std::optional<nsr::AvmValue> { return std::nullopt; },
            [](const nsr::VmInstruction &) { return false; },
            [](const nsr::VmInstruction &) -> std::optional<bool> { return std::nullopt; },
            [&returnUnderflowReported](nsr::VmOpcode) { returnUnderflowReported = true; },
            [](const nsr::VmInstruction &) { return false; },
            [](const nsr::VmInstruction &) { return false; });
        bool vmNotTakenCallback = false;
        const auto vmNotTakenResult = nsr::executeVmControlFlow(
            nsr::lowerAvm1Action(0x9d, 6, 4), false,
            [&vmNotTakenCallback](const nsr::VmInstruction &) {
                vmNotTakenCallback = true;
                return true;
            });
        bool vmIfFalseCallback = false;
        const auto vmIfFalseResult = nsr::executeVmControlFlow(
            nsr::lowerAbcInstruction(0x12, 28), false,
            [&vmIfFalseCallback](const nsr::VmInstruction &) {
                vmIfFalseCallback = true;
                return true;
            });
        std::vector<nsr::AvmValue> vmCallOperandStack{1., 2., 3.};
        const auto vmCallArguments = nsr::popVmArguments(
            2, [&vmCallOperandStack] {
                auto value = std::move(vmCallOperandStack.back());
                vmCallOperandStack.pop_back();
                return value;
            });
        std::vector<nsr::AvmValue> vmArrayInitializerStack{10., 20., 2.};
        const auto vmArrayInitializerResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x42, 6, 40), vmArrayInitializerStack);
        std::vector<nsr::AvmValue> vmObjectInitializerStack{
            QStringLiteral("first"), 1., QStringLiteral("second"), 2., 2.};
        const auto vmObjectInitializerResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x43, 6, 41), vmObjectInitializerStack);
        std::vector<nsr::AvmValue> vmLoadVariableStack{QStringLiteral("score")};
        const auto vmLoadVariableResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x1c, 6, 42), vmLoadVariableStack);
        std::vector<nsr::AvmValue> vmStoreVariableStack{
            QStringLiteral("score"), 18.};
        const auto vmStoreVariableResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x1d, 6, 43), vmStoreVariableStack);
        std::vector<nsr::AvmValue> vmGetMemberStack{
            vmAvm1MemberObject, QStringLiteral("health")};
        const auto vmGetMemberResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x4e, 6, 44), vmGetMemberStack);
        std::vector<nsr::AvmValue> vmSetMemberStack{
            vmAvm1MemberObject, QStringLiteral("health"), 9.};
        const auto vmSetMemberResult = dispatchVmInstruction(
            nsr::lowerAvm1Action(0x4f, 6, 45), vmSetMemberStack);
        auto vmStoreRegister = nsr::lowerAvm1Action(0x87, 6, 46);
        vmStoreRegister.immediate = 2;
        std::vector<nsr::AvmValue> vmStoreRegisterStack{77.};
        const auto vmStoreRegisterResult = dispatchVmInstruction(
            vmStoreRegister, vmStoreRegisterStack);
        const auto abcDuplicate = nsr::lowerAbcInstruction(0x2a, 12);
        const auto abcJump = nsr::lowerAbcInstruction(0x10, 20);
        auto abcKillLocal = nsr::lowerAbcInstruction(0x08, 32);
        auto abcGetLocal = nsr::lowerAbcInstruction(0x62, 33);
        auto abcSetLocal = nsr::lowerAbcInstruction(0x63, 34);
        auto abcGetScopeObject = nsr::lowerAbcInstruction(0x65, 37);
        const auto abcGetOuterScope = nsr::lowerAbcInstruction(0x67, 38);
        const auto abcGetOuterScopeWide = nsr::lowerAbcInstruction(0xd9, 39);
        const auto abcGetGlobalScope = nsr::lowerAbcInstruction(0x64, 40);
        const auto abcGetGlobalScopeWide = nsr::lowerAbcInstruction(0xd8, 41);
        const auto abcPushWith = nsr::lowerAbcInstruction(0x1c, 42);
        const auto abcPopScope = nsr::lowerAbcInstruction(0x1d, 43);
        const auto abcPushScope = nsr::lowerAbcInstruction(0x30, 44);
        const auto abcPushByteLiteral = nsr::lowerAbcInstruction(0x24, 45);
        const auto abcHasNext = nsr::lowerAbcInstruction(0x1f, 28);
        auto abcNewArray = nsr::lowerAbcInstruction(0x56, 46);
        abcNewArray.immediate = 2;
        auto abcNewObject = nsr::lowerAbcInstruction(0x55, 47);
        abcNewObject.immediate = 2;
        abcKillLocal.immediate = 1;
        abcGetLocal.immediate = 1;
        abcSetLocal.immediate = 1;
        abcGetScopeObject.immediate = 1;
        const auto abcCompactGetLocal = nsr::lowerAbcInstruction(0xd3, 35);
        const auto abcCompactSetLocal = nsr::lowerAbcInstruction(0xd7, 36);
        std::vector<nsr::AvmValue> abcLocals{10., 20., 30., 40.};
        const auto loadAbcLocal = [&abcLocals](uint32_t index)
            -> std::optional<nsr::AvmValue> {
            if (index >= abcLocals.size())
                return std::nullopt;
            return abcLocals[index];
        };
        const auto storeAbcLocal = [&abcLocals](uint32_t index, nsr::AvmValue &&value) {
            if (index >= abcLocals.size())
                return false;
            abcLocals[index] = std::move(value);
            return true;
        };
        const auto clearAbcLocal = [&abcLocals](uint32_t index) {
            if (index < abcLocals.size())
                abcLocals[index] = std::monostate{};
            return true;
        };
        const std::vector<nsr::AvmValue> abcScopes{
            QStringLiteral("outer-scope"), QStringLiteral("inner-scope")};
        const auto loadAbcScope = [&abcScopes](uint32_t index)
            -> std::optional<nsr::AvmValue> {
            if (index >= abcScopes.size())
                return std::nullopt;
            return abcScopes[index];
        };
        std::vector<nsr::AvmValue> abcLocalStack{84.};
        const bool abcLocalStoreExecuted = nsr::executeVmLocalOperation(
            abcSetLocal, abcLocalStack, loadAbcLocal, storeAbcLocal, clearAbcLocal);
        const bool abcLocalLoadExecuted = nsr::executeVmLocalOperation(
            abcGetLocal, abcLocalStack, loadAbcLocal, storeAbcLocal, clearAbcLocal);
        const bool abcLocalClearExecuted = nsr::executeVmLocalOperation(
            abcKillLocal, abcLocalStack, loadAbcLocal, storeAbcLocal, clearAbcLocal);
        auto abcOutOfRangeKill = abcKillLocal;
        abcOutOfRangeKill.immediate = 99;
        const bool abcOutOfRangeKillExecuted = nsr::executeVmLocalOperation(
            abcOutOfRangeKill, abcLocalStack, loadAbcLocal, storeAbcLocal,
            clearAbcLocal);
        std::vector<nsr::AvmValue> emptyLocalStack;
        const bool abcLocalStoreUnderflow = nsr::executeVmLocalOperation(
            abcSetLocal, emptyLocalStack, loadAbcLocal, storeAbcLocal, clearAbcLocal);
        const auto dispatchAbcFrame = [&](const nsr::VmInstruction &instruction,
                                          std::vector<nsr::AvmValue> &stack) {
            return nsr::executeVmInstruction(
                instruction, stack,
                [](uint16_t) -> std::optional<nsr::AvmValue> { return std::nullopt; },
                [](uint16_t) -> std::optional<nsr::AvmValue> { return std::nullopt; },
                [](const nsr::VmInstruction &) { return false; },
                [](const nsr::VmInstruction &) -> std::optional<bool> {
                    return std::nullopt;
                },
                [](nsr::VmOpcode) {},
                [&](const nsr::VmInstruction &valueInstruction) {
                    auto popValue = [&]() {
                        auto value = std::move(stack.back());
                        stack.pop_back();
                        return value;
                    };
                    return nsr::executeVmBinaryExpansion(
                        valueInstruction, stack, popValue,
                        [](const nsr::VmInstruction &, nsr::AvmValue left,
                           nsr::AvmValue right) {
                            return std::array<nsr::AvmValue, 3>{
                                std::move(left), std::move(right), true};
                        });
                },
                [&](const nsr::VmInstruction &localInstruction) {
                    if (localInstruction.opcode == nsr::VmOpcode::ConstructObject) {
                        auto popValue = [&]() {
                            auto value = std::move(stack.back());
                            stack.pop_back();
                            return value;
                        };
                        return nsr::executeVmObjectConstruction(
                            localInstruction, stack, popValue,
                            [](const nsr::VmInstruction &) {
                                return std::make_shared<nsr::AvmObject>();
                            },
                            [](const nsr::AvmObjectPtr &object, uint32_t,
                               nsr::AvmValue name, nsr::AvmValue value) {
                                object->set(nsr::avmString(name), std::move(value));
                            },
                            [](nsr::AvmObjectPtr object, uint32_t) {
                                return nsr::AvmValue(std::move(object));
                            });
                    }
                    if (localInstruction.opcode == nsr::VmOpcode::ConstructArray) {
                        auto popValue = [&]() {
                            auto value = std::move(stack.back());
                            stack.pop_back();
                            return value;
                        };
                        return nsr::executeVmArrayConstruction(
                            localInstruction, stack, popValue,
                            [](const nsr::VmInstruction &) {
                                return std::make_shared<nsr::AvmObject>();
                            },
                            [](const nsr::AvmObjectPtr &array, uint32_t index,
                               uint32_t count, nsr::AvmValue value) {
                                array->set(QString::number(count - index - 1),
                                           std::move(value));
                            },
                            [](nsr::AvmObjectPtr array, uint32_t count) {
                                array->set("length", double(count));
                                return nsr::AvmValue(std::move(array));
                            });
                    }
                    if (localInstruction.opcode == nsr::VmOpcode::PushLiteral)
                        return nsr::executeVmPushLiteral(
                            localInstruction, stack, 255.);
                    if (localInstruction.opcode == nsr::VmOpcode::PushScope ||
                        localInstruction.opcode == nsr::VmOpcode::PushWith ||
                        localInstruction.opcode == nsr::VmOpcode::PopScope)
                        return true;
                    if (localInstruction.opcode == nsr::VmOpcode::LoadScope)
                        return nsr::executeVmScopeLoad(
                            localInstruction, stack, loadAbcScope);
                    if (localInstruction.opcode == nsr::VmOpcode::LoadGlobalScope)
                        return nsr::executeVmScopeLoad(
                            localInstruction, stack,
                            [](uint32_t) -> std::optional<nsr::AvmValue> {
                                return QStringLiteral("global-scope");
                            });
                    return nsr::executeVmLocalOperation(
                        localInstruction, stack, loadAbcLocal, storeAbcLocal,
                        clearAbcLocal);
                });
        };
        std::vector<nsr::AvmValue> centralLocalStack;
        const auto centralLocalDispatch = dispatchAbcFrame(
            abcCompactGetLocal, centralLocalStack);
        std::vector<nsr::AvmValue> centralScopeStack;
        const auto centralScopeDispatch = dispatchAbcFrame(
            abcGetScopeObject, centralScopeStack);
        std::vector<nsr::AvmValue> centralGlobalScopeStack;
        const auto centralGlobalScopeDispatch = dispatchAbcFrame(
            abcGetGlobalScope, centralGlobalScopeStack);
        std::vector<nsr::AvmValue> scopeStackOperationOperands;
        std::vector<nsr::AvmValue> emptyDuplicateStack;
        const auto duplicateDispatch = dispatchAbcFrame(
            abcDuplicate, emptyDuplicateStack);
        const auto pushWithDispatch = dispatchAbcFrame(
            abcPushWith, scopeStackOperationOperands);
        const auto popScopeDispatch = dispatchAbcFrame(
            abcPopScope, scopeStackOperationOperands);
        const auto pushScopeDispatch = dispatchAbcFrame(
            abcPushScope, scopeStackOperationOperands);
        std::vector<nsr::AvmValue> canonicalLiteralStack;
        const auto canonicalLiteralDispatch = dispatchAbcFrame(
            abcPushByteLiteral, canonicalLiteralStack);
        std::vector<nsr::AvmValue> canonicalExpansionStack{
            QStringLiteral("array"), 2.};
        const auto canonicalExpansionDispatch = dispatchAbcFrame(
            abcHasNext, canonicalExpansionStack);
        std::vector<nsr::AvmValue> canonicalArrayStack{
            QStringLiteral("first"), QStringLiteral("second")};
        const auto canonicalArrayDispatch = dispatchAbcFrame(
            abcNewArray, canonicalArrayStack);
        std::vector<nsr::AvmValue> canonicalObjectStack{
            QStringLiteral("first"), 1., QStringLiteral("second"), 2.};
        const auto canonicalObjectDispatch = dispatchAbcFrame(
            abcNewObject, canonicalObjectStack);
        auto abcOutOfRangeScope = abcGetScopeObject;
        abcOutOfRangeScope.immediate = 99;
        std::vector<nsr::AvmValue> emptyScopeStack;
        const auto invalidScopeDispatch = dispatchAbcFrame(
            abcOutOfRangeScope, emptyScopeStack);
        const bool abcLocalOperationsLowered =
            abcKillLocal.opcode == nsr::VmOpcode::ClearLocal &&
            abcGetLocal.opcode == nsr::VmOpcode::LoadLocal &&
            abcSetLocal.opcode == nsr::VmOpcode::StoreLocal &&
            abcCompactGetLocal.opcode == nsr::VmOpcode::LoadLocal &&
            abcCompactGetLocal.immediate == 3 &&
            abcCompactSetLocal.opcode == nsr::VmOpcode::StoreLocal &&
            abcCompactSetLocal.immediate == 3 && abcLocalStoreExecuted &&
            abcGetScopeObject.opcode == nsr::VmOpcode::LoadScope &&
            abcGetOuterScope.opcode == nsr::VmOpcode::LoadScope &&
            abcGetOuterScopeWide.opcode == nsr::VmOpcode::LoadScope &&
            abcGetGlobalScope.opcode == nsr::VmOpcode::LoadGlobalScope &&
            abcGetGlobalScopeWide.opcode == nsr::VmOpcode::LoadGlobalScope &&
            abcPushWith.opcode == nsr::VmOpcode::PushWith &&
            abcPopScope.opcode == nsr::VmOpcode::PopScope &&
            abcPushScope.opcode == nsr::VmOpcode::PushScope &&
            abcPushByteLiteral.opcode == nsr::VmOpcode::PushLiteral &&
            abcHasNext.opcode == nsr::VmOpcode::BinaryExpansion &&
            abcNewArray.opcode == nsr::VmOpcode::ConstructArray &&
            abcNewObject.opcode == nsr::VmOpcode::ConstructObject &&
            abcLocalLoadExecuted && abcLocalClearExecuted &&
            abcOutOfRangeKillExecuted && !abcLocalStoreUnderflow &&
            duplicateDispatch == nsr::VmExecutionResult::Executed &&
            emptyDuplicateStack.size() == 2 &&
            std::holds_alternative<std::monostate>(emptyDuplicateStack[0]) &&
            std::holds_alternative<std::monostate>(emptyDuplicateStack[1]) &&
            centralLocalDispatch == nsr::VmExecutionResult::Executed &&
            centralLocalStack.size() == 1 &&
            std::get<double>(centralLocalStack.front()) == 40. &&
            centralScopeDispatch == nsr::VmExecutionResult::Executed &&
            centralScopeStack.size() == 1 &&
            std::get<QString>(centralScopeStack.front()) == "inner-scope" &&
            centralGlobalScopeDispatch == nsr::VmExecutionResult::Executed &&
            centralGlobalScopeStack.size() == 1 &&
            std::get<QString>(centralGlobalScopeStack.front()) == "global-scope" &&
            pushWithDispatch == nsr::VmExecutionResult::Executed &&
            popScopeDispatch == nsr::VmExecutionResult::Executed &&
            pushScopeDispatch == nsr::VmExecutionResult::Executed &&
            scopeStackOperationOperands.empty() &&
            canonicalLiteralDispatch == nsr::VmExecutionResult::Executed &&
            canonicalLiteralStack.size() == 1 &&
            std::get<double>(canonicalLiteralStack.front()) == 255. &&
            canonicalExpansionDispatch == nsr::VmExecutionResult::Executed &&
            canonicalExpansionStack.size() == 3 &&
            std::get<QString>(canonicalExpansionStack[0]) == "array" &&
            std::get<double>(canonicalExpansionStack[1]) == 2. &&
            std::get<bool>(canonicalExpansionStack[2]) &&
            canonicalArrayDispatch == nsr::VmExecutionResult::Executed &&
            canonicalArrayStack.size() == 1 &&
            std::get<QString>(std::get<nsr::AvmObjectPtr>(
                                  canonicalArrayStack.front())->get("0")) == "first" &&
            std::get<QString>(std::get<nsr::AvmObjectPtr>(
                                  canonicalArrayStack.front())->get("1")) == "second" &&
            nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                               canonicalArrayStack.front())->get("length")) == 2. &&
            canonicalObjectDispatch == nsr::VmExecutionResult::Executed &&
            canonicalObjectStack.size() == 1 &&
            nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                               canonicalObjectStack.front())->get("first")) == 1. &&
            nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                               canonicalObjectStack.front())->get("second")) == 2. &&
            invalidScopeDispatch == nsr::VmExecutionResult::Failed &&
            emptyScopeStack.empty() &&
            abcLocalStack.size() == 1 && std::get<double>(abcLocalStack.front()) == 84. &&
            std::holds_alternative<std::monostate>(abcLocals[1]) &&
            std::get<double>(abcLocals[2]) == 30. &&
            emptyLocalStack.empty();
        bool abcComparisonBranchesLowered = true;
        for (const auto opcode : {uint8_t(0x0c), uint8_t(0x0d), uint8_t(0x0e),
                                  uint8_t(0x0f), uint8_t(0x13), uint8_t(0x14),
                                  uint8_t(0x15), uint8_t(0x16), uint8_t(0x17),
                                  uint8_t(0x18), uint8_t(0x19), uint8_t(0x1a)}) {
            abcComparisonBranchesLowered =
                abcComparisonBranchesLowered &&
                nsr::lowerAbcInstruction(opcode, 24).opcode == nsr::VmOpcode::BranchIf;
        }
        bool abcValueOperationsLowered = true;
        for (const auto opcode : {uint8_t(0x50), uint8_t(0x51), uint8_t(0x52),
                                  uint8_t(0x70), uint8_t(0x71), uint8_t(0x72),
                                  uint8_t(0x73), uint8_t(0x74), uint8_t(0x75),
                                  uint8_t(0x76), uint8_t(0x79), uint8_t(0x7a),
                                  uint8_t(0x7b), uint8_t(0x81), uint8_t(0x83),
                                  uint8_t(0x84), uint8_t(0x85), uint8_t(0x88),
                                  uint8_t(0x95),
                                  uint8_t(0xdf), uint8_t(0xe0), uint8_t(0xe1),
                                  uint8_t(0xe2), uint8_t(0xe3), uint8_t(0xe4),
                                  uint8_t(0xe5),
                                  uint8_t(0x8f), uint8_t(0x90), uint8_t(0x91),
                                  uint8_t(0x93),
                                  uint8_t(0x96), uint8_t(0x97), uint8_t(0xc0),
                                  uint8_t(0xc1), uint8_t(0xc4)}) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(opcode, 24).opcode ==
                    nsr::VmOpcode::UnaryOperation;
        }
        for (const auto opcode : {uint8_t(0xb2), uint8_t(0xe8)}) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(opcode, 24).opcode ==
                    nsr::VmOpcode::UnaryOperation;
        }
        for (uint16_t opcode = 0x9a; opcode <= 0x9d; ++opcode) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(uint8_t(opcode), 24).opcode ==
                    nsr::VmOpcode::BinaryOperation;
        }
        for (const auto opcode : {uint8_t(0x9e), uint8_t(0x9f), uint8_t(0xc5),
                                  uint8_t(0xc6), uint8_t(0xc7)}) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(opcode, 24).opcode ==
                    nsr::VmOpcode::BinaryOperation;
        }
        for (uint16_t opcode = 0xa0; opcode <= 0xb0; ++opcode) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(uint8_t(opcode), 24).opcode ==
                    nsr::VmOpcode::BinaryOperation;
        }
        for (uint16_t opcode = 0xb5; opcode <= 0xb9; ++opcode) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(uint8_t(opcode), 24).opcode ==
                    nsr::VmOpcode::BinaryOperation;
        }
        for (const auto opcode : {uint8_t(0x1e), uint8_t(0x23), uint8_t(0x87), uint8_t(0x98), uint8_t(0xb1),
                                  uint8_t(0xb3), uint8_t(0xb4),
                                  uint8_t(0xe9), uint8_t(0xea)}) {
            abcValueOperationsLowered =
                abcValueOperationsLowered &&
                nsr::lowerAbcInstruction(opcode, 24).opcode ==
                    nsr::VmOpcode::BinaryOperation;
        }
        std::vector<nsr::AvmValue> abcExpansionStack{QStringLiteral("object"), 1.};
        const bool abcExpansionExecuted = nsr::executeVmBinaryExpansion(
            abcHasNext, abcExpansionStack,
            [&abcExpansionStack] {
                auto value = std::move(abcExpansionStack.back());
                abcExpansionStack.pop_back();
                return value;
            },
            [](const nsr::VmInstruction &, nsr::AvmValue left, nsr::AvmValue right) {
                return std::array<nsr::AvmValue, 3>{
                    std::move(left), std::move(right), nsr::AvmValue(true)};
            });
        check(abcHasNext.opcode == nsr::VmOpcode::BinaryExpansion && abcExpansionExecuted &&
                  abcExpansionStack.size() == 3 &&
                  std::get<QString>(abcExpansionStack[0]) == "object" &&
                  std::get<double>(abcExpansionStack[1]) == 1. &&
                  std::get<bool>(abcExpansionStack[2]),
              "Canonical binary expansion did not preserve its 2-in/3-out stack shape");
        const std::vector<uint8_t> abcProgramBytes{0xa1, 0x20, 0x90, 0x0c};
        const auto abcOpcodeTable = nsr::lowerAbcOpcodeTable(
            abcProgramBytes.data(), abcProgramBytes.size());
        const auto cachedAbcUnary = nsr::lowerAbcInstruction(
            abcOpcodeTable[2], abcProgramBytes[2], 2);
        const bool abcOpcodeTableLowered =
            abcOpcodeTable.size() == abcProgramBytes.size() &&
            abcOpcodeTable[0] == nsr::VmOpcode::BinaryOperation &&
            abcOpcodeTable[1] == nsr::VmOpcode::PushLiteral &&
            cachedAbcUnary.opcode == nsr::VmOpcode::UnaryOperation &&
            cachedAbcUnary.source == nsr::VmSource::Abc &&
            cachedAbcUnary.sourceOpcode == 0x90 && cachedAbcUnary.sourceOffset == 2 &&
            abcOpcodeTable[3] == nsr::VmOpcode::BranchIf;
        const auto abcBranchTable = nsr::lowerAbcInstruction(0x1b, 30);
        const auto defaultBranchTableEntry = nsr::vmBranchTableEntry(abcBranchTable, -1, 2);
        const auto firstBranchTableEntry = nsr::vmBranchTableEntry(abcBranchTable, 0, 2);
        const auto lastBranchTableEntry = nsr::vmBranchTableEntry(abcBranchTable, 2, 2);
        const auto pastBranchTableEntry = nsr::vmBranchTableEntry(abcBranchTable, 3, 2);
        std::vector<nsr::AvmValue> emptyAbcStack;
        const bool abcEmptyDuplicate = nsr::executeVmStackOperation(
            abcDuplicate.opcode, emptyAbcStack, true);
        std::vector<nsr::AvmValue> abcLiteralPushStack;
        bool abcLiteralPushesLowered = true;
        for (const auto opcode : {uint8_t(0x20), uint8_t(0x21), uint8_t(0x26),
                                  uint8_t(0x27), uint8_t(0x28)}) {
            const auto instruction = nsr::lowerAbcInstruction(opcode, 0);
            nsr::AvmValue literal;
            if (opcode == 0x20)
                literal = nullptr;
            else if (opcode == 0x21)
                literal = std::monostate{};
            else if (opcode == 0x26)
                literal = true;
            else if (opcode == 0x27)
                literal = false;
            else
                literal = std::numeric_limits<double>::quiet_NaN();
            const auto pushed = nsr::executeVmPushLiteral(
                instruction, abcLiteralPushStack, std::move(literal));
            abcLiteralPushesLowered = abcLiteralPushesLowered &&
                                      instruction.opcode == nsr::VmOpcode::PushLiteral && pushed;
        }
        std::vector<nsr::AvmValue> abcOperandLiteralStack;
        const auto executeAbcLiteral = [&abcOperandLiteralStack](uint8_t opcode,
                                                                 uint32_t offset,
                                                                 nsr::AvmValue literal) {
            const auto instruction = nsr::lowerAbcInstruction(opcode, offset);
            return instruction.opcode == nsr::VmOpcode::PushLiteral &&
                   nsr::executeVmPushLiteral(
                       instruction, abcOperandLiteralStack, std::move(literal));
        };
        const bool abcOperandLiteralsLowered =
            executeAbcLiteral(0x24, 4, 255.) && executeAbcLiteral(0x25, 8, -17.) &&
            executeAbcLiteral(0x2c, 12, QStringLiteral("pool")) &&
            executeAbcLiteral(0x2d, 16, -9.) &&
            executeAbcLiteral(0x2e, 20, 4294967295.) &&
            executeAbcLiteral(0x2f, 24, 3.5) &&
            executeAbcLiteral(0x22, 28, 0.) &&
            executeAbcLiteral(0x31, 32, QString()) &&
            executeAbcLiteral(0x33, 36, 0.) &&
            executeAbcLiteral(0x54, 40, 0.);
        check(sharedStackProgram.size() == 3 && sharedSwap && sharedDuplicate && sharedPop &&
                  sharedStack.size() == 2 && std::get<double>(sharedStack[0]) == 2. &&
                  std::get<double>(sharedStack[1]) == 1. &&
                  std::get<double>(binaryOperandResult) == 72. &&
                  binaryOperandStack.empty() &&
                  std::get<double>(unaryOperandResult) == 6. &&
                  unaryOperandStack.empty() &&
                  canonicalBinaryInstruction.opcode == nsr::VmOpcode::BinaryOperation &&
                  canonicalBinaryExecuted && canonicalBinaryStack.size() == 1 &&
                  std::get<double>(canonicalBinaryStack.front()) == 5. &&
                  canonicalUnaryInstruction.opcode == nsr::VmOpcode::UnaryOperation &&
                  canonicalUnaryExecuted && canonicalUnaryStack.size() == 1 &&
                  std::get<double>(canonicalUnaryStack.front()) == -3. &&
                  vmJumpResult == nsr::VmExecutionResult::ControlFlow &&
                  vmConditionalResult == nsr::VmExecutionResult::ControlFlow &&
                  vmNotTakenResult == nsr::VmControlFlowResult::NotTaken &&
                  !vmNotTakenCallback &&
                  vmIfFalseResult == nsr::VmControlFlowResult::Taken &&
                  vmIfFalseCallback &&
                  vmJumpCallback && vmConditionalCallback &&
                  sharedStackProgram[0].vmInstruction.source == nsr::VmSource::Avm1 &&
                  sharedStackProgram[0].vmInstruction.sourceVersion == 6 &&
                  sharedStackProgram[0].vmInstruction.sourceOffset == 0 &&
                  abcDuplicate.source == nsr::VmSource::Abc &&
                  abcDuplicate.sourceOffset == 12 && abcEmptyDuplicate &&
                  abcJump.opcode == nsr::VmOpcode::Jump &&
                  abcJump.sourceOpcode == 0x10 && abcJump.sourceOffset == 20 &&
                  abcValueOperationsLowered && abcLocalOperationsLowered &&
                  abcOpcodeTableLowered &&
                  allAvm1ValueOpsLowered &&
                  emptyAbcStack.size() == 2 &&
                  std::holds_alternative<std::monostate>(emptyAbcStack[0]) &&
                  std::holds_alternative<std::monostate>(emptyAbcStack[1]),
              "AVM1 and ABC stack opcodes did not lower to shared VM operations with provenance");
        check(!nsr::avm1ConditionTruthy(QStringLiteral("0"), 4) &&
                  !nsr::avm1ConditionTruthy(QStringLiteral("0"), 6) &&
                  nsr::avm1ConditionTruthy(QStringLiteral("0"), 7) &&
                  !nsr::avm1ConditionTruthy(QStringLiteral("not a number"), 4) &&
                  !nsr::avm1ConditionTruthy(QStringLiteral("not a number"), 6) &&
                  nsr::avm1ConditionTruthy(QStringLiteral("not a number"), 7),
              "Shared AVM1 ActionIf truthiness did not preserve the SWF 7 string change");
        check(abcLiteralPushesLowered && abcLiteralPushStack.size() == 5 &&
                  std::holds_alternative<std::nullptr_t>(abcLiteralPushStack[0]) &&
                  std::holds_alternative<std::monostate>(abcLiteralPushStack[1]) &&
                  std::get<bool>(abcLiteralPushStack[2]) &&
                  !std::get<bool>(abcLiteralPushStack[3]) &&
                  std::isnan(std::get<double>(abcLiteralPushStack[4])),
              "ABC literal pushes did not lower to the shared canonical Push operation");
        check(abcOperandLiteralsLowered && abcOperandLiteralStack.size() == 10 &&
                  std::get<double>(abcOperandLiteralStack[0]) == 255. &&
                  std::get<double>(abcOperandLiteralStack[1]) == -17. &&
                  std::get<QString>(abcOperandLiteralStack[2]) == "pool" &&
                  std::get<double>(abcOperandLiteralStack[3]) == -9. &&
                  std::get<double>(abcOperandLiteralStack[4]) == 4294967295. &&
                  std::get<double>(abcOperandLiteralStack[5]) == 3.5 &&
                  std::get<double>(abcOperandLiteralStack[6]) == 0. &&
                  std::get<QString>(abcOperandLiteralStack[7]).isEmpty() &&
                  std::get<double>(abcOperandLiteralStack[8]) == 0. &&
                  std::get<double>(abcOperandLiteralStack[9]) == 0.,
              "Operand-bearing ABC Push values did not lower to canonical literals");
        check(vmCallArguments.size() == 2 &&
                  std::get<double>(vmCallArguments[0]) == 2. &&
                  std::get<double>(vmCallArguments[1]) == 3. &&
                  vmCallOperandStack.size() == 1 &&
                  std::get<double>(vmCallOperandStack.front()) == 1.,
              "Shared VM call argument extraction changed source argument order");
        check(vmArrayInitializerResult == nsr::VmExecutionResult::Executed &&
                  vmArrayInitializerStack.size() == 1 &&
                  nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                      vmArrayInitializerStack.front())->get("0")) == 20. &&
                  nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                      vmArrayInitializerStack.front())->get("1")) == 10. &&
                  nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                      vmArrayInitializerStack.front())->get("length")) == 2.,
              "AVM1 InitArray changed canonical stack handling or element order");
        check(vmObjectInitializerResult == nsr::VmExecutionResult::Executed &&
                  vmObjectInitializerStack.size() == 1 &&
                  nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                      vmObjectInitializerStack.front())->get("first")) == 1. &&
                  nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                      vmObjectInitializerStack.front())->get("second")) == 2.,
              "AVM1 InitObject changed canonical stack handling or property order");
        check(vmLoadVariableResult == nsr::VmExecutionResult::Executed &&
                  vmLoadVariableStack.size() == 1 &&
                  nsr::avmNumber(vmLoadVariableStack.front()) == 12.,
              "AVM1 GetVariable did not use canonical stack execution");
        check(vmStoreVariableResult == nsr::VmExecutionResult::Executed &&
                  vmStoreVariableStack.empty() &&
                  nsr::avmNumber(vmAvm1Variables.value("score")) == 18.,
              "AVM1 SetVariable did not use canonical stack execution");
        check(vmGetMemberResult == nsr::VmExecutionResult::Executed &&
                  vmGetMemberStack.size() == 1 &&
                  nsr::avmNumber(vmGetMemberStack.front()) == 3.,
              "AVM1 GetMember did not use canonical stack execution");
        check(vmSetMemberResult == nsr::VmExecutionResult::Executed &&
                  vmSetMemberStack.empty() &&
                  nsr::avmNumber(vmAvm1MemberObject->get("health")) == 9.,
              "AVM1 SetMember did not use canonical stack execution");
        check(vmStoreRegisterResult == nsr::VmExecutionResult::Executed &&
                  vmStoreRegisterStack.size() == 1 &&
                  nsr::avmNumber(vmStoreRegisterStack.front()) == 77. &&
                  nsr::avmNumber(pushRegisters[2]) == 77.,
              "AVM1 StoreRegister did not preserve the stack top and store its value");
        check(returnValueResult == nsr::VmExecutionResult::ReturnedValue &&
                  returnValueStack.size() == 1 &&
                  std::get_if<QString>(&returnValueStack.front()) &&
                  std::get<QString>(returnValueStack.front()) ==
                      QStringLiteral("returned") &&
                  returnVoidResult == nsr::VmExecutionResult::ReturnedVoid &&
                  returnVoidStack.empty() &&
                  emptyReturnValueResult == nsr::VmExecutionResult::Failed &&
                  emptyReturnValueStack.empty() && returnUnderflowReported,
              "Canonical VM returns did not preserve the value, clear the frame stack, or report underflow");
        check(nsr::vmBranchConditionMet(nsr::VmOpcode::BranchIf, true) &&
                  !nsr::vmBranchConditionMet(nsr::VmOpcode::BranchIf, false) &&
                  nsr::vmBranchConditionMet(nsr::VmOpcode::BranchIfTrue, true) &&
                  !nsr::vmBranchConditionMet(nsr::VmOpcode::BranchIfTrue, false) &&
                  nsr::vmBranchConditionMet(nsr::VmOpcode::BranchIfFalse, false) &&
                  !nsr::vmBranchConditionMet(nsr::VmOpcode::BranchIfFalse, true) &&
                  !nsr::vmBranchConditionMet(nsr::VmOpcode::Jump, true),
              "Shared VM conditional branch decision did not preserve source branch polarity");
        check(abcComparisonBranchesLowered &&
                  abcBranchTable.opcode == nsr::VmOpcode::BranchTable &&
                  defaultBranchTableEntry == std::optional<size_t>(0) &&
                  firstBranchTableEntry == std::optional<size_t>(1) &&
                  lastBranchTableEntry == std::optional<size_t>(3) &&
                  pastBranchTableEntry == std::optional<size_t>(0),
              "ABC comparison or table branches did not lower to canonical VM control flow");
        check(compiledJumpProgram.size() == 2 &&
                  compiledJumpProgram[0].vmInstruction.opcode == nsr::VmOpcode::Jump &&
                  compiledJumpProgram[0].vmInstruction.branchTarget ==
                      nsr::VmBranchTarget::Instruction &&
                  compiledJumpProgram[0].vmInstruction.branchTargetIndex == 1 &&
                  resolvedJumpResult == nsr::VmBranchResult::Taken &&
                  resolvedJumpIndex == 1 &&
                  invalidJumpResult == nsr::VmBranchResult::Invalid &&
                  invalidJumpIndex == 7 && endJumpResult == nsr::VmBranchResult::End &&
                  endJumpIndex == size_t(compiledJumpProgram.size()),
              "AVM1 Jump did not resolve once to a canonical instruction index");
        check(compiledPushProgram.size() == 1 &&
                  compiledPushProgram[0].vmInstruction.opcode == nsr::VmOpcode::PushValues &&
                  compiledPushProgram[0].vmInstruction.operands.size() == 5 &&
                  std::get<QString>(compiledPushProgram[0].vmInstruction.operands[0].literal) ==
                      "hi" &&
                  std::get<bool>(compiledPushProgram[0].vmInstruction.operands[1].literal) &&
                  std::get<double>(compiledPushProgram[0].vmInstruction.operands[2].literal) ==
                      42. &&
                  compiledPushProgram[0].vmInstruction.operands[3].kind ==
                      nsr::VmOperandKind::Register &&
                  compiledPushProgram[0].vmInstruction.operands[3].index == 2 &&
                  compiledPushProgram[0].vmInstruction.operands[4].kind ==
                      nsr::VmOperandKind::Constant &&
                  compiledPushProgram[0].vmInstruction.operands[4].index == 1 &&
                  loweredPushExecuted && loweredPushStack.size() == 5 &&
                  std::get<double>(loweredPushStack[3]) == 84. &&
                  std::get<QString>(loweredPushStack[4]) == "one",
              "AVM1 ActionPush did not lower typed literals and dynamic references");
        s.open(dir + "/avm1-stack-math-demo.swf");
        const auto moduloValue = s.avm1GlobalProperty("moduloValue");
        const auto duplicateValue = s.avm1GlobalProperty("duplicateValue");
        const auto swappedDifference = s.avm1GlobalProperty("swappedDifference");
        const auto convertedNumber = s.avm1GlobalProperty("convertedNumber");
        const auto convertedString = s.avm1GlobalProperty("convertedString");
        const auto incrementValue = s.avm1GlobalProperty("incrementValue");
        const auto decrementValue = s.avm1GlobalProperty("decrementValue");
        const auto typeOfNumber = s.avm1GlobalProperty("typeOfNumber");
        const auto typeOfString = s.avm1GlobalProperty("typeOfString");
        const auto evalValue = s.avm1GlobalProperty("evalValue");
        const auto absoluteValue = s.avm1GlobalProperty("absoluteValue");
        check(s.playable && std::get_if<double>(&moduloValue) &&
                  std::get<double>(moduloValue) == 2. &&
                  std::get_if<double>(&duplicateValue) &&
                  std::get<double>(duplicateValue) == 24. &&
                  std::get_if<double>(&swappedDifference) &&
                  std::get<double>(swappedDifference) == -7. &&
                  std::get_if<double>(&convertedNumber) &&
                  std::get<double>(convertedNumber) == 12.5 &&
                  std::get_if<QString>(&convertedString) &&
                  std::get<QString>(convertedString) == "42" &&
                  std::get_if<double>(&incrementValue) &&
                  std::get<double>(incrementValue) == 9. &&
                  std::get_if<double>(&decrementValue) &&
                  std::get<double>(decrementValue) == 7. &&
                  std::get_if<QString>(&typeOfNumber) &&
                  std::get<QString>(typeOfNumber) == "number" &&
                  std::get_if<QString>(&typeOfString) &&
                  std::get<QString>(typeOfString) == "string" &&
                  std::get_if<double>(&evalValue) && std::get<double>(evalValue) == 17. &&
                  std::get_if<double>(&absoluteValue) &&
                  std::get<double>(absoluteValue) == 14.,
              "AVM1 stack, numeric conversion, or Math.abs action cluster failed");
        s.open(dir + "/avm1-function-demo.swf");
        const auto avm1FunctionResult = s.avm1GlobalProperty("functionResult");
        check(s.playable && std::get_if<double>(&avm1FunctionResult) &&
                  std::get<double>(avm1FunctionResult) == 42.,
              "AVM1 DefineFunction/CallFunction/Return did not preserve parameter and return values");
        s.open(dir + "/avm1-new-object-demo.swf");
        const auto avm1ConstructedObject = s.avm1GlobalProperty("createdObject");
        const auto newObjectRecords = nsr::Movie::decodeActionRecords(
            s.movie->frameScripts.value(0).front(), s.movie->swf.version);
        const auto newObjectIndex = std::find_if(
            newObjectRecords.cbegin(), newObjectRecords.cend(),
            [](const nsr::ActionRecord &record) { return record.opcode == 0x40; });
        check(s.playable, "AVM1 NewObject fixture was not playable");
        const auto constructedObject = std::get_if<nsr::AvmObjectPtr>(&avm1ConstructedObject);
        check(constructedObject && *constructedObject,
              "AVM1 NewObject did not push a constructed object");
        const auto constructedMember = constructedObject && *constructedObject
                                           ? (*constructedObject)->get("constructedValue")
                                           : nsr::AvmValue(std::monostate{});
        const auto constructedMemberValue = std::get_if<double>(&constructedMember);
        check(constructedMemberValue && *constructedMemberValue == 42.,
              "AVM1 NewObject did not assign the constructor argument to this");
        check(newObjectIndex != newObjectRecords.cend() &&
                  newObjectIndex->payload.isEmpty() &&
                  std::next(newObjectIndex) != newObjectRecords.cend() &&
                  std::next(newObjectIndex)->opcode == 0x1d &&
                  std::next(newObjectIndex)->offset == newObjectIndex->offset + 1,
              "AVM1 NewObject did not preserve its operandless boundary and next action");
        s.open(dir + "/avm1-function-boundary-demo.swf");
        const auto functionBoundaryActions = nsr::Movie::decodeActionRecords(
            s.movie->frameScripts.value(0).front(), s.movie->swf.version);
        check(functionBoundaryActions.size() == 2 &&
                  functionBoundaryActions[0].opcode == 0x9b &&
                  functionBoundaryActions[0].payload.size() == 8 &&
                  functionBoundaryActions[1].opcode == 0x06 &&
                  functionBoundaryActions[1].offset == 11,
              "Parameterized ActionDefineFunction did not resume at the next action");
        s.open(dir + "/bad-avm1-function-parameter-demo.swf");
        bool truncatedFunctionParameterRejected = false;
        try {
            nsr::Movie::decodeActionRecords(s.movie->frameScripts.value(0).front(),
                                            s.movie->swf.version);
        } catch (...) {
            truncatedFunctionParameterRejected = true;
        }
        check(truncatedFunctionParameterRejected,
              "ActionDefineFunction read a parameter name beyond its ActionLength");
            s.open(dir + "/avm1-function-parameter-counts-demo.swf");
            const auto twoParameterFunctionRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            check(twoParameterFunctionRecords.size() == 3 &&
                      twoParameterFunctionRecords[0].opcode == 0x9b &&
                      twoParameterFunctionRecords[0].payload.size() == 10 &&
                      twoParameterFunctionRecords[1].opcode == 0x8e &&
                      twoParameterFunctionRecords[1].payload.size() == 15 &&
                      twoParameterFunctionRecords[2].opcode == 0x06 &&
                      twoParameterFunctionRecords[1].offset == 13 &&
                      twoParameterFunctionRecords[2].offset == 31,
                  "Two-parameter DefineFunction records mis-sized their repeat fields or bodies");
        s.open(dir + "/avm1-function2-register-demo.swf");
        const auto function2RegisterRecords = nsr::Movie::decodeActionRecords(
            s.movie->frameScripts.value(0).front(), s.movie->swf.version);
        const auto function2Result = s.avm1GlobalProperty("function2Result");
        check(s.playable && std::get_if<double>(&function2Result) &&
                  std::get<double>(function2Result) == 42.,
              "DefineFunction2 parameter register failed");
        check(function2RegisterRecords.size() >= 2 &&
                  function2RegisterRecords[0].opcode == 0x8e &&
                  function2RegisterRecords[1].offset ==
                      function2RegisterRecords[0].offset + 3 +
                          function2RegisterRecords[0].payload.size(),
              "DefineFunction2 following-action boundary failed");
        s.open(dir + "/avm1-function2-preload-root-demo.swf");
        const auto preloadRootRecords = nsr::Movie::decodeActionRecords(
            s.movie->frameScripts.value(0).front(), s.movie->swf.version);
        const auto preloadedRoot = s.avm1GlobalProperty("preloadedRoot");
        const auto expectedPreloadedRoot = s.avm1GlobalProperty("_root");
        const auto actualRootObject = std::get_if<nsr::AvmObjectPtr>(&preloadedRoot);
        const auto expectedRootObject = std::get_if<nsr::AvmObjectPtr>(&expectedPreloadedRoot);
        check(s.playable && actualRootObject && *actualRootObject &&
                  expectedRootObject && *expectedRootObject &&
                  *actualRootObject == *expectedRootObject,
              "DefineFunction2 PreloadRootFlag did not initialize register 1 from the movie root");
        check(preloadRootRecords.size() >= 2 && preloadRootRecords[0].opcode == 0x8e &&
                  preloadRootRecords[0].payload.size() >= 2 &&
                  preloadRootRecords[1].offset ==
                      preloadRootRecords[0].offset + 3 + preloadRootRecords[0].payload.size(),
              "DefineFunction2 PreloadRoot body shifted the following action");
        s.open(dir + "/avm1-function2-suppress-arguments-demo.swf");
        check(nsr::avmNumber(s.avm1GlobalProperty("afterFlagProbe")) == 1.,
              "SuppressArguments should preserve the following action");
        for (const auto *flagFixture : {"avm1-function2-root-parent-global-demo.swf"}) {
            s.open(dir + "/" + flagFixture);
            const auto flagBlocks = s.movie->timeline.frameScripts.value(0);
            const auto flagRecords = flagBlocks.isEmpty()
                                        ? QVector<nsr::ActionRecord>{}
                                        : nsr::Movie::decodeActionRecords(
                                              flagBlocks.front(), s.movie->swf.version);
            check(!flagRecords.isEmpty() && flagRecords.front().opcode == 0x8e &&
                      !s.executeActionRecords(flagRecords) &&
                      std::holds_alternative<std::monostate>(
                          s.avm1GlobalProperty("afterFlagProbe")),
                  "Unsupported DefineFunction2 flags did not stop safely at their function boundary");
        }
        s.open(dir + "/avm1-property-demo.swf");
        const auto xProperty = s.avm1GlobalProperty("xProperty");
        const auto currentFrameProperty = s.avm1GlobalProperty("currentFrameProperty");
        check(s.playable && std::get_if<double>(&xProperty) &&
                  std::get<double>(xProperty) == 12. &&
                  std::get_if<double>(&currentFrameProperty) &&
                  std::get<double>(currentFrameProperty) == 1.,
              "AVM1 GetProperty/SetProperty did not preserve property index and stack order");
        nsr::AvmSession wideTranslationSession;
        wideTranslationSession.open(
            dir + "/avm1-wide-script-translation-swf4-demo.swf");
        check(wideTranslationSession.playable &&
                  std::abs(nsr::avmNumber(
                      wideTranslationSession.avm1GlobalProperty("wideX")) + 1852.) < .001 &&
                  std::abs(nsr::avmNumber(
                      wideTranslationSession.avm1GlobalProperty("wideY")) + 1900.) < .001,
              "AVM1 script-set _x/_y translations outside the signed 16.16 range were clipped");
        nsr::AvmSession mousePosition;
        mousePosition.open(dir + "/avm1-mouse-position-swf4-demo.swf");
        mousePosition.resolution = {650, 550};
        check(std::abs(nsr::avmNumber(mousePosition.avm1GlobalProperty("rootMouseX"))) < .001 &&
                  std::abs(nsr::avmNumber(mousePosition.avm1GlobalProperty("rootMouseY"))) < .001 &&
                  std::abs(nsr::avmNumber(mousePosition.avm1GlobalProperty("childMouseX"))) < .001 &&
                  std::abs(nsr::avmNumber(mousePosition.avm1GlobalProperty("childMouseY"))) < .001,
              "AVM1 _xmouse/_ymouse should be zero before the first pointer input");
        mousePosition.enqueueInput({"mousemove", 300, 200, false});
        mousePosition.advance(1. / mousePosition.movie->swf.fps);
        const auto rootMouseX = mousePosition.avm1GlobalProperty("rootMouseX");
        const auto rootMouseY = mousePosition.avm1GlobalProperty("rootMouseY");
        const auto childMouseX = mousePosition.avm1GlobalProperty("childMouseX");
        const auto childMouseY = mousePosition.avm1GlobalProperty("childMouseY");
        check(mousePosition.playable && std::abs(nsr::avmNumber(rootMouseX) - 300.) < .001 &&
                  std::abs(nsr::avmNumber(rootMouseY) - 200.) < .001 &&
                  std::abs(nsr::avmNumber(childMouseX) - 100.) < .001 &&
                  std::abs(nsr::avmNumber(childMouseY) - 150.) < .001,
              "AVM1 _xmouse/_ymouse did not map the pointer into root and transformed clip space");
        nsr::AvmSession signedScaleSession;
        signedScaleSession.open(dir + "/avm1-signed-scale-property-swf4-demo.swf");
        const auto signedScaleRootValue = signedScaleSession.avm1GlobalProperty("_root");
        const auto signedScaleRoot = std::get_if<nsr::AvmObjectPtr>(&signedScaleRootValue);
        const auto observedXScale = signedScaleSession.avm1GlobalProperty("observedXScale");
        const auto observedYScale = signedScaleSession.avm1GlobalProperty("observedYScale");
        check(signedScaleSession.playable && signedScaleRoot && *signedScaleRoot &&
                  std::abs(nsr::avmNumber((*signedScaleRoot)->get("scaleX")) + .5) < .001 &&
                  std::abs(nsr::avmNumber((*signedScaleRoot)->get("scaleY")) - .5) < .001 &&
                  std::abs(nsr::avmNumber(observedXScale) - 50.) < .001 &&
                  std::abs(nsr::avmNumber(observedYScale) - 50.) < .001,
              "SWF4 GetProperty scale reads must return positive magnitudes after a flip");
        // A mirrored placement decomposes to rotation 180 with a compensating axis
        // skew. Re-applying positive scales must leave the child mirrored horizontally
        // (x=-25) but upright vertically (y=+25); dropping the skew flips both axes.
        nsr::AvmSession mirroredScaleSession;
        mirroredScaleSession.open(dir + "/avm1-mirrored-parent-script-scale-demo.swf");
        mirroredScaleSession.advance(1. / mirroredScaleSession.movie->swf.fps);
        const auto mirroredState = mirroredScaleSession.debugScalarState();
        check(mirroredScaleSession.playable &&
                  std::abs(mirroredState.value(QStringLiteral(
                      "avm1.clip._root.mir#1.probe#1.x")).toDouble() + 25.) < .001 &&
                  std::abs(mirroredState.value(QStringLiteral(
                      "avm1.clip._root.mir#1.probe#1.y")).toDouble() - 25.) < .001 &&
                  std::abs(mirroredState.value(QStringLiteral(
                      "avm1.clip._root.mir#1.scaleX")).toDouble() - .5) < .001 &&
                  std::abs(mirroredState.value(QStringLiteral(
                      "avm1.clip._root.mir#1.scaleY")).toDouble() - .5) < .001,
              "A script-rescaled mirrored clip flipped its Y axis instead of keeping its skew");
        s.open(dir + "/avm1-dynamic-display-width-demo.swf");
        const auto initialPadWidth = s.avm1GlobalProperty("initialPadWidth");
        check(s.playable && std::get_if<double>(&initialPadWidth) &&
                  std::abs(std::get<double>(initialPadWidth) - 1.) < .1,
              "AVM1 _width did not report the initial narrow timeline frame bounds");
        s.advance(1. / s.movie->swf.fps);
        const auto widePadWidth = s.avm1GlobalProperty("widePadWidth");
        check(std::get_if<double>(&widePadWidth) &&
                  std::abs(std::get<double>(widePadWidth) - 40.) < .1,
              "AVM1 _width kept stale bounds after a timeline clip widened");
        s.open(dir + "/avm1-key-hit-test-demo.swf");
        const auto hitPoint = s.avm1GlobalProperty("hitPoint");
        const auto missPoint = s.avm1GlobalProperty("missPoint");
        const auto unresolvedHit = s.avm1GlobalProperty("unresolvedHit");
        const auto rightDownBefore = s.avm1GlobalProperty("rightDown");
        const auto keyActionBlocks = s.movie->timeline.frameScripts.value(0);
        const auto keyRecords = keyActionBlocks.isEmpty()
                                    ? QVector<nsr::ActionRecord>{}
                                    : nsr::Movie::decodeActionRecords(
                                          keyActionBlocks.front(), s.movie->swf.version);
        check(s.playable && keyActionBlocks.size() == 1,
              "AVM1 key/hitTest fixture did not produce one playable root action block");
        check(std::get_if<bool>(&hitPoint) && std::get<bool>(hitPoint),
              "AVM1 MovieClip.hitTest rejected an in-bounds point");
        check(std::get_if<bool>(&missPoint) && !std::get<bool>(missPoint),
              "AVM1 MovieClip.hitTest accepted an out-of-bounds point");
        check(std::get_if<bool>(&unresolvedHit) && !std::get<bool>(unresolvedHit),
              "AVM1 MovieClip.hitTest did not return false for an unresolved clip");
        check(std::get_if<bool>(&rightDownBefore) && !std::get<bool>(rightDownBefore),
              "AVM1 Key.isDown did not start released");
        s.enqueueInput({QStringLiteral("key:RIGHT"), 0, 0, true, 0});
        s.advance(0.);
        const bool heldActionSucceeded = s.executeActionRecords(keyRecords);
        const auto rightDownWhileHeld = s.avm1GlobalProperty("rightDown");
        check(heldActionSucceeded && std::get_if<bool>(&rightDownWhileHeld) &&
                  std::get<bool>(rightDownWhileHeld),
              "AVM1 Key.isDown did not observe a held key");
        s.enqueueInput({QStringLiteral("key:RIGHT"), 0, 0, false, 0});
        s.advance(0.);
        const bool releasedActionSucceeded = s.executeActionRecords(keyRecords);
        const auto rightDownAfterRelease = s.avm1GlobalProperty("rightDown");
        check(releasedActionSucceeded && std::get_if<bool>(&rightDownAfterRelease) &&
                  !std::get<bool>(rightDownAfterRelease),
              "AVM1 Key.isDown did not clear a released key");
        s.open(dir + "/avm1-greater-demo.swf");
        const auto avm1NumericGreater = s.avm1GlobalProperty("numericGreater");
        const auto avm1StringGreater = s.avm1GlobalProperty("stringGreater");
        check(s.playable && std::get_if<bool>(&avm1NumericGreater) &&
                  std::get<bool>(avm1NumericGreater) &&
                  std::get_if<bool>(&avm1StringGreater) &&
                  std::get<bool>(avm1StringGreater),
              "AVM1 ActionGreater did not preserve arg2 > arg1 for numbers and strings");
        s.open(dir + "/avm1-comparison-demo.swf");
        const auto comparisonIs = [&s](const QString &name, bool expected) {
            const auto value = s.avm1GlobalProperty(name);
            return std::get_if<bool>(&value) && std::get<bool>(value) == expected;
        };
        check(s.playable &&
                  comparisonIs("legacyEquals", true) &&
                  comparisonIs("legacyLess", true) &&
                  comparisonIs("stringLess", true) &&
                  comparisonIs("abstractLessString", true) &&
                  comparisonIs("abstractLessNumber", true) &&
                  std::holds_alternative<std::monostate>(
                      s.avm1GlobalProperty("abstractLessNaN")) &&
                  comparisonIs("abstractEqualsNumberString", true) &&
                  comparisonIs("abstractEqualsBoolNumber", true) &&
                  comparisonIs("abstractEqualsNullUndefined", true) &&
                  comparisonIs("strictEqualsDifferentTypes", false) &&
                  comparisonIs("strictEqualsSameType", true) &&
                  comparisonIs("greaterNumber", true) &&
                  comparisonIs("stringGreater", true),
              "AVM1 comparison opcode cluster mishandled type coercion or stack order");
        {
            nsr::AvmSession rootActionSession;
            rootActionSession.open(dir + "/ruffle-import/tell_target/test.swf");
            check(rootActionSession.playable &&
                      nsr::avmString(rootActionSession.avm1GlobalProperty(QStringLiteral("n"))) ==
                          QStringLiteral("root"),
                  "SWF 5 root frame DoAction did not initialize the root variable before child actions");
        }
        {
            const auto pin = QJsonDocument::fromJson(bytes(
                dir + "/avm1-loadmovie-target-clip-swf5-demo.assertions.json")).object();
            QStringList traceMessages;
            QStringList loadDiagnostics;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&traceMessages, &loadDiagnostics](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
                if (record.scope.starts_with("avm1.loadmovie") ||
                    record.scope.starts_with("avm1.queue") ||
                    record.scope.starts_with("avm1.level"))
                    loadDiagnostics << QString::fromStdString(record.scope + ":" + record.message);
            });
            nsr::AvmSession targetClipLoadSession;
            targetClipLoadSession.open(dir + "/avm1-loadmovie-target-clip-swf5-demo.swf");
            targetClipLoadSession.resume();
            targetClipLoadSession.advanceFrames(2);
            logger.setSink({});
            logger.setMinimum(nsr::LogLevel::Debug);
            check(targetClipLoadSession.playable && !targetClipLoadSession.paused &&
                      traceMessages == QStringList{pin.value("avm1_trace").toString()},
                  qPrintable(QString("SWF 5 GetURL2 did not load the local SWF 6 movie into its target clip; trace=%1")
                                 .arg(traceMessages.join(QStringLiteral(" | "))) +
                             QStringLiteral("\n") + loadDiagnostics.join(QStringLiteral("\n"))));
        }
        {
            const auto pin = QJsonDocument::fromJson(bytes(
                dir + "/avm1-loadmovienum-xml-callback-swf5-demo.assertions.json")).object();
            QStringList traceMessages;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Info);
            logger.setSink([&traceMessages](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
            });
            nsr::AvmSession xmlLoadSession;
            xmlLoadSession.open(dir + "/avm1-loadmovienum-xml-callback-swf5-demo.swf");
            xmlLoadSession.resume();
            xmlLoadSession.advanceFrames(4);
            logger.setSink({});
            logger.setMinimum(nsr::LogLevel::Debug);
            const auto expectedTrace =
                pin.value("avm1_trace").toString().split('\n');
            check(xmlLoadSession.playable && xmlLoadSession.movie->swf.version == 5 &&
                      traceMessages == expectedTrace,
                  qPrintable(QString("SWF 5 loadMovieNum/XML.load callback mismatch: %1")
                                 .arg(traceMessages.join(QStringLiteral(" | ")))));
        }
        for (const auto &fixture : {"typeof_globals", "swf5_encoding", "issue_1086", "lessthan2_swf5",
                                    "equals2_swf5", "string_methods_swfv5", "swf5_global_funcs",
                                    "swf5_no_closure", "enumerate", "as_set_prop_flags_version_swf5",
                                    "form_loader_encoding_2",
                                    "target_clip_swf5", "this_swf5",
                                    "swf5_to_6_cross_call",
                                    "swf5_xml_event_handler_context",
                                    "swf4_actions_bool", "divide_swf4", "swf4_function_calls",
                                    "equals_swf4_alt", "lessthan_swf4_alt", "getproperty_swf4",
                                    "target_paths/swf4"})
            checkImportedStartTrace(dir, fixture);
        for (const auto version : {4, 5}) {
            s.open(dir + QString("/avm1-global-values-swf%1-demo.swf").arg(version));
            const auto expected = version == 4 ? QStringLiteral("undefined") : QStringLiteral("number");
            check(nsr::avmString(s.avm1GlobalProperty("typeNaN")) == expected &&
                      nsr::avmString(s.avm1GlobalProperty("typeInfinity")) == expected &&
                      nsr::avm1vm::strictEquals(s.avm1GlobalProperty("lessUndefined"), false),
                  "AVM1 global numeric constants or comparison version gate failed");
        }
        const auto avm1LegacyBooleanResultsMatch = [&s]() {
            const auto matches = [&s](const QString &name, bool expected) {
                const auto value = s.avm1GlobalProperty(name);
                const auto boolean = std::get_if<bool>(&value);
                return boolean && *boolean == expected;
            };
            return s.playable &&
                   matches("equalsTrue", true) && matches("equalsFalse", false) &&
                   matches("lessTrue", true) && matches("andTrue", true) &&
                   matches("orFalse", false) && matches("notTrue", true) &&
                   matches("stringEqualsTrue", true) && matches("stringLessTrue", true);
        };
        s.open(dir + "/avm1-boolean-results-swf4-demo.swf");
        check(avm1LegacyBooleanResultsMatch(),
              "SWF 4 comparison/logical values must remain Boolean before string conversion");
        s.open(dir + "/avm1-boolean-results-swf5-demo.swf");
        check(avm1LegacyBooleanResultsMatch(),
              "SWF 5 legacy comparison/logical actions did not return Boolean values");
        s.open(dir + "/avm1-unicode-string-actions-demo.swf");
        const auto unicodeStringLength = s.avm1GlobalProperty("stringLength");
        const auto unicodeMbStringLength = s.avm1GlobalProperty("mbStringLength");
        const auto unicodeStringExtract = s.avm1GlobalProperty("unicodeExtract");
        const auto unicodeMbStringExtract = s.avm1GlobalProperty("unicodeMbExtract");
        check(s.playable && s.movie->swf.version == 6 &&
                  std::get_if<double>(&unicodeStringLength) &&
                  std::get<double>(unicodeStringLength) == 3. &&
                  std::get_if<double>(&unicodeMbStringLength) &&
                  std::get<double>(unicodeMbStringLength) == 3. &&
                  std::get_if<QString>(&unicodeStringExtract) &&
                  std::get<QString>(unicodeStringExtract) == QString::fromUtf8("é") &&
                  std::get_if<QString>(&unicodeMbStringExtract) &&
                  std::get<QString>(unicodeMbStringExtract) == QString::fromUtf8("é"),
              "SWF 6 AVM1 string actions did not preserve UTF-8 character indexing");
        s.open(dir + "/avm1-divide-zero-swf4-demo.swf");
        const auto swf4DivideZero = s.avm1GlobalProperty("divideZero");
        check(s.playable && std::get_if<QString>(&swf4DivideZero) &&
                  std::get<QString>(swf4DivideZero) == "#ERROR#",
              "SWF 4 ActionDivide by zero did not return #ERROR#");
        s.open(dir + "/avm1-divide-zero-swf5-demo.swf");
        const auto swf5DivideZero = s.avm1GlobalProperty("divideZero");
        check(s.playable && std::get_if<double>(&swf5DivideZero) &&
                  std::isinf(std::get<double>(swf5DivideZero)) &&
                  std::get<double>(swf5DivideZero) > 0.,
              "SWF 5 ActionDivide by zero did not return positive infinity");
        s.open(dir + "/avm1-numeric-coercion-swf4-demo.swf");
        const auto swf4InvalidAdd = s.avm1GlobalProperty("invalidAdd");
        const auto swf4InvalidSubtract = s.avm1GlobalProperty("invalidSubtract");
        const auto swf4InvalidMultiply = s.avm1GlobalProperty("invalidMultiply");
        const auto swf4InvalidDivide = s.avm1GlobalProperty("invalidDivide");
        const auto swf4InvalidEquals = s.avm1GlobalProperty("invalidEqualsZero");
        const auto swf4InvalidLess = s.avm1GlobalProperty("invalidLess");
        const auto nanDivisor = s.avm1GlobalProperty("nanDivisor");
        check(nsr::avm1vm::strictEquals(s.avm1GlobalProperty("numericPrefix"), -203.) &&
                  nsr::avm1vm::strictEquals(s.avm1GlobalProperty("nanEqualsZero"), false) &&
                  std::get_if<double>(&nanDivisor) && std::isnan(std::get<double>(nanDivisor)),
              "SWF 4 numeric prefixes and numeric NaN must survive arithmetic conversion");
        check(s.playable && std::get_if<double>(&swf4InvalidAdd) &&
                  std::get<double>(swf4InvalidAdd) == 2. &&
                  std::get_if<double>(&swf4InvalidSubtract) &&
                  std::get<double>(swf4InvalidSubtract) == -2. &&
                  std::get_if<double>(&swf4InvalidMultiply) &&
                  std::get<double>(swf4InvalidMultiply) == 0. &&
                  std::get_if<QString>(&swf4InvalidDivide) &&
                  std::get<QString>(swf4InvalidDivide) == "#ERROR#" &&
                  nsr::avm1vm::strictEquals(swf4InvalidEquals, true) &&
                  nsr::avm1vm::strictEquals(swf4InvalidLess, true),
              "SWF 4 legacy numeric actions did not convert invalid strings to zero");
        s.open(dir + "/avm1-numeric-coercion-swf5-demo.swf");
        const auto swf5InvalidAdd = s.avm1GlobalProperty("invalidAdd");
        const auto swf5InvalidSubtract = s.avm1GlobalProperty("invalidSubtract");
        const auto swf5InvalidMultiply = s.avm1GlobalProperty("invalidMultiply");
        const auto swf5InvalidDivide = s.avm1GlobalProperty("invalidDivide");
        const auto swf5InvalidEquals = s.avm1GlobalProperty("invalidEqualsZero");
        const auto swf5InvalidLess = s.avm1GlobalProperty("invalidLess");
        check(s.playable && std::get_if<double>(&swf5InvalidAdd) &&
                  std::isnan(std::get<double>(swf5InvalidAdd)) &&
                  std::get_if<double>(&swf5InvalidSubtract) &&
                  std::isnan(std::get<double>(swf5InvalidSubtract)) &&
                  std::get_if<double>(&swf5InvalidMultiply) &&
                  std::isnan(std::get<double>(swf5InvalidMultiply)) &&
                  std::get_if<double>(&swf5InvalidDivide) &&
                  std::isnan(std::get<double>(swf5InvalidDivide)) &&
                  std::get_if<bool>(&swf5InvalidEquals) &&
                  !std::get<bool>(swf5InvalidEquals) &&
                  std::get_if<bool>(&swf5InvalidLess) &&
                  !std::get<bool>(swf5InvalidLess),
              "SWF 5 invalid arithmetic conversion did not preserve NaN");
        s.open(dir + "/avm1-local-demo.swf");
        const auto definedLocalResult = s.avm1GlobalProperty("definedLocalResult");
        const auto replacedLocalResult = s.avm1GlobalProperty("replacedLocalResult");
        const auto preservedLocalResult = s.avm1GlobalProperty("preservedLocalResult");
        check(s.playable && std::get_if<double>(&definedLocalResult) &&
                  std::get<double>(definedLocalResult) == 42. &&
                  std::get_if<double>(&replacedLocalResult) &&
                  std::get<double>(replacedLocalResult) == 2. &&
                  std::get_if<double>(&preservedLocalResult) &&
                  std::get<double>(preservedLocalResult) == 7. &&
                  std::holds_alternative<std::monostate>(
                      s.avm1GlobalProperty("undefinedLocalResult")),
              "AVM1 ActionDefineLocal/ActionDefineLocal2 lost stack or existing-value semantics");
        s.open(dir + "/avm1-enumeration-demo.swf");
        const auto enumerateSentinel = s.avm1GlobalProperty("enumerateSentinelUndefined");
        const auto enumerate2Sentinel = s.avm1GlobalProperty("enumerate2SentinelUndefined");
        check(s.playable && std::get_if<bool>(&enumerateSentinel) &&
                  std::get<bool>(enumerateSentinel) &&
                  std::get_if<bool>(&enumerate2Sentinel) &&
                  std::get<bool>(enumerate2Sentinel),
              "AVM1 ActionEnumerate/ActionEnumerate2 lost object keys or sentinel semantics");
        s.open(dir + "/avm1-substring-demo.swf");
        const auto substringNormal = s.avm1GlobalProperty("substringNormal");
        const auto substringReversed = s.avm1GlobalProperty("substringReversed");
        check(s.playable && std::get_if<QString>(&substringNormal) &&
                  std::get<QString>(substringNormal) == "bcd" &&
                  std::get_if<QString>(&substringReversed) &&
                  std::get<QString>(substringReversed) == "bcd",
              "AVM1 String.substring method lost argument or endpoint-order semantics");
        s.open(dir + "/button-sound-demo.swf");
        check(s.playable && s.movie->buttonSounds.value(2).size() == 4 &&
                  s.movie->buttonSounds.value(2).front().soundId == 7 &&
                  s.movie->buttonSounds.value(2)[0].info.loopCount == 1 &&
                  s.movie->buttonSounds.value(2)[1].info.loopCount == 2 &&
                  s.movie->buttonSounds.value(2)[2].info.loopCount == 3 &&
                  s.movie->buttonSounds.value(2)[3].info.loopCount == 4,
              "DefineButtonSound state transitions were not decoded");
        // The button chips paint via per-record DefineButton2 color
        // transforms over one solid-black character (gray idle mul 0.6015
        // add 82, blue hover, red press) and the label is a DefineText
        // character in the same state records (SnakeMania menu buttons).
        const auto menuRecords = s.movie->buttonRecords.value(2);
        check(menuRecords.size() == 6 &&
                  menuRecords[0].stateFlags == 1 && menuRecords[0].characterId == 9 &&
                  menuRecords[0].depth == 1 &&
                  qFuzzyCompare(menuRecords[0].colorMul.x(), 0.6015625f) &&
                  qFuzzyCompare(menuRecords[0].colorMul.y(), 0.6015625f) &&
                  qFuzzyCompare(menuRecords[0].colorMul.z(), 0.6015625f) &&
                  qRound(menuRecords[0].colorAdd.x()) == 82 &&
                  qRound(menuRecords[0].colorAdd.y()) == 82 &&
                  qRound(menuRecords[0].colorAdd.z()) == 82 &&
                  menuRecords[1].stateFlags == 2 &&
                  menuRecords[1].colorMul.x() == 0.f && menuRecords[1].colorAdd.z() > 254.f &&
                  menuRecords[2].stateFlags == 0x0c &&
                  menuRecords[2].colorAdd.x() > 254.f &&
                  menuRecords[3].characterId == 21 && menuRecords[3].depth == 2,
              "DefineButton2 per-record color transforms or state text were not decoded");
        s.takeSoundEvents();
        const auto hasButtonSound = [](const std::vector<nsr::SoundEvent> &events,
                                       uint16_t loopCount) {
            return std::any_of(events.cbegin(), events.cend(), [&](const nsr::SoundEvent &event) {
                return event.action == "start" && event.assetId == 7 && event.hasLoops &&
                       event.loopCount == loopCount;
            });
        };
        s.enqueueInput({"mousemove", 240, 140, false, 0});
        s.advance(.01);
        check(hasButtonSound(s.takeSoundEvents(), 2),
              "Idle-to-over button transition did not dispatch slot 1 sound");
        s.enqueueInput({"mousemove", 1000, 1000, false, 0});
        s.advance(.01);
        check(hasButtonSound(s.takeSoundEvents(), 1),
              "Over-to-idle button transition did not dispatch slot 0 sound");
        s.enqueueInput({"mousemove", 240, 140, false, 0});
        s.advance(.01);
        s.takeSoundEvents();
        s.enqueueInput({"mouse", 240, 140, true, 0});
        s.advance(.01);
        check(hasButtonSound(s.takeSoundEvents(), 3),
              "Over-up-to-over-down button transition did not dispatch slot 2 sound");
        s.enqueueInput({"mouse", 240, 140, false, 0});
        s.advance(.01);
        check(hasButtonSound(s.takeSoundEvents(), 4),
              "Over-down-to-over-up button transition did not dispatch slot 3 sound");
        s.open(dir + "/bad-button-sound-demo.swf");
        check(!s.playable && s.movie->warnings.join(" ").contains("DefineButtonSound"),
              "Malformed DefineButtonSound was accepted without diagnostics");
        s.open(dir + "/sound-multi-demo.swf");
        check(s.playable && s.movie->sounds.size() == 2 && s.movie->sounds[8].format == "PCM LE" &&
                  s.movie->sounds[8].channels == 1 && s.movie->sounds[8].bits == 8 &&
                  s.movie->sounds[9].format == "MP3",
              "Multi-sound demo formats were not preserved");
        s.open(dir + "/sound-unsupported-demo.swf");
        check(s.playable && s.movie->sounds.value(13).format == "codec 4" &&
                  s.movie->sounds.value(13).data.size() == 2,
              "Unsupported sound codec was not classified safely");
        // The reference logs the failed DefineSound tag and keeps loading
        // (tag_utils.rs:86-90), so the malformed sound degrades to a warning.
        bool badSoundLoaded = false;
        try {
            s.open(dir + "/bad-sound-demo.swf");
            badSoundLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(badSoundLoaded, "Malformed sound demo was rejected instead of degraded like the reference");
        s.open(dir + "/unsupported-tag-matrix.swf");
        check(!s.playable && s.movie->warnings.join(" ").contains("Tag 999") &&
                  s.movie->warnings.size() <= 16,
              "Unsupported tag matrix was not bounded and explicitly diagnosed");
        s.open(dir + "/bad-font4-demo.swf");
        check(!s.playable && s.movie->warnings.join(" ").contains("DefineFont4"),
              "Malformed DefineFont4 was accepted without diagnostics");
        s.open(dir + "/binary-data-demo.swf");
        check(s.playable && s.movie->binaryData.value(42) == QByteArray("embedded-loader-data") &&
                  s.movie->background == QColor(24, 34, 52) &&
                  std::any_of(s.movie->assets.cbegin(), s.movie->assets.cend(),
                              [](const nsr::Asset &asset) { return asset.kind == "BinaryData"; }),
              "DefineBinaryData tail or following SetBackgroundColor tag was not retained");
        // The reference logs the failed DefineBinaryData tag and keeps loading
        // (tag_utils.rs:86-90), so the truncated prefix degrades to a warning.
        bool shortBinaryDataLoaded = false;
        try {
            s.open(dir + "/bad-binary-data-prefix-demo.swf");
            shortBinaryDataLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(shortBinaryDataLoaded,
              "DefineBinaryData rejected a truncated six-byte fixed prefix instead of degrading like the reference");
        s.open(dir + "/timeline-metadata-demo.swf");
        check(s.playable && s.movie->metadata == "<demo version=\"1\"/>" &&
                  s.movie->frameLabels.value(0) == "gameplay" &&
                  s.movie->fontNames.value(5) == "DemoFont" &&
                  s.movie->scalingGrids.value(1).width() > 0 &&
                  // The two text-metadata payloads keep the reference's field layout, so the
                  // retained bytes are the CSMTableHint + ZONERECORD and the flag byte +
                  // Thickness/Sharpness + Reserved byte (docs/swf-spec-19.txt:4610-4626 and
                  // 4829-4845; ../RuffleTrace/swf/src/read.rs:1164-1189 and 920-934 reject a
                  // thickness hint of 3 or a grid fit of 3).
                  s.movie->fontAlignZones.value(1) ==
                      QByteArray::fromHex("40020000e8030000200303") &&
                  s.movie->textSettings.value(1) ==
                      QByteArray::fromHex("48000000000000000000") &&
                  s.movie->fontNames.value(9) == "DemoFont4" &&
                  s.movie->font4Data.value(9) == QByteArray("cff-data"),
              "Timeline metadata and scene/frame labels were not retained");
        // The reference logs the failed Metadata tag and keeps loading
        // (tag_utils.rs:86-90), so both envelope defects degrade to warnings.
        bool unterminatedMetadataLoaded = false;
        try {
            s.open(dir + "/bad-metadata-unterminated-demo.swf");
            unterminatedMetadataLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(unterminatedMetadataLoaded,
              "Metadata rejected a STRING without a terminator instead of degrading like the reference");
        bool trailingMetadataLoaded = false;
        try {
            s.open(dir + "/bad-metadata-trailing-demo.swf");
            trailingMetadataLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(trailingMetadataLoaded,
              "Metadata rejected bytes after the bounded STRING instead of degrading like the reference");
        // The reference tolerates FileAttributes envelope length variance: it reads the flag
        // word when present (`../RuffleTrace/swf/src/read.rs:1828-1830`) and only warns on
        // remaining tag bytes (`:642`), and the header-section parse defaults on error
        // (`:158-162`). Both variants therefore LOAD with a warning, matching ruffle.
        bool shortFileAttributesLoaded = false;
        try {
            s.open(dir + "/bad-file-attributes-short-demo.swf");
            shortFileAttributesLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(shortFileAttributesLoaded,
              "FileAttributes rejected a truncated four-byte flags field like the reference does not");
        bool trailingFileAttributesLoaded = false;
        try {
            s.open(dir + "/bad-file-attributes-trailing-demo.swf");
            trailingFileAttributesLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(trailingFileAttributesLoaded,
              "FileAttributes rejected payload bytes after its four-byte flags field like the reference does not");
        // The reference logs the failed DefineScalingGrid tag and keeps loading
        // (tag_utils.rs:86-90), so both envelope defects degrade to warnings.
        bool truncatedScalingGridLoaded = false;
        try {
            s.open(dir + "/bad-scaling-grid-truncated-demo.swf");
            truncatedScalingGridLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(truncatedScalingGridLoaded,
              "DefineScalingGrid rejected a missing RECT instead of degrading like the reference");
        bool trailingScalingGridLoaded = false;
        try {
            s.open(dir + "/bad-scaling-grid-trailing-demo.swf");
            trailingScalingGridLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(trailingScalingGridLoaded,
              "DefineScalingGrid rejected bytes after its RECT instead of degrading like the reference");
        s.open(dir + "/scene-label-u32-demo.swf");
        check(s.playable && s.movie->frameLabels.value(0x40000000u) == "gameplay" &&
                  !s.movie->warnings.join(" ").contains("Scene/frame label data decode failed"),
              "DefineSceneAndFrameLabelData rejected EncodedU32 fields or null-terminated names");
        s.open(dir + "/bad-scene-label-string-boundary-demo.swf");
        check(s.movie->frameLabels.isEmpty(),
              "Truncated scene-label string created a partial frame label");
        check(s.movie->background == QColor(12, 34, 56),
              "Truncated scene-label string hid the following background tag");
        check(s.movie->warnings.join(" ").contains("Scene/frame label data decode failed"),
              "Truncated scene-label string was not diagnosed within its tag");
        s.open(dir + "/bad-scene-label-trailing-boundary-demo.swf");
        check(s.movie->background == QColor(12, 34, 56) &&
                  s.movie->warnings.join(" ").contains("Scene/frame label data has trailing bytes"),
              "Trailing SceneAndFrameLabelData bytes hid the following tag");
        s.open(dir + "/frame-label-pre-v6-demo.swf");
        check(s.playable && s.movie->frameLabels.value(0) == "legacy" &&
                  !s.movie->frameAnchors.contains(0),
              "FrameLabel interpreted an anchor byte before SWF version 6");
        s.open(dir + "/bad-frame-label-string-boundary-demo.swf");
        check(s.movie->frameLabels.isEmpty() &&
                  s.movie->background == QColor(56, 34, 12) &&
                  s.movie->warnings.join(" ").contains("FrameLabel tag decode failed"),
              "Truncated FrameLabel string crossed its tag boundary or hid the next tag");
        s.open(dir + "/bad-frame-label-trailing-boundary-demo.swf");
        check(s.movie->frameLabels.isEmpty() &&
                  s.movie->background == QColor(56, 34, 12) &&
                  s.movie->warnings.join(" ").contains("FrameLabel tag has trailing bytes"),
              "Trailing FrameLabel bytes crossed its tag boundary or hid the next tag");
        s.open(dir + "/producer-debug-metadata-demo.swf");
        check(s.playable && s.movie->productInfo.size() == 26 &&
                  s.movie->debugId == QByteArray::fromRawData("\0\1\2\3\4\5\6\7\10\11\12\13\14\15\16\17", 16),
              "ProductInfo/DebugID fixed-size metadata was not retained");
        check(s.movie->background == QColor(12, 34, 56),
              "Parsing ProductInfo/DebugID did not resume at the following tag");
        check(!s.movie->warnings.join(" ").contains("Tag 41") &&
                  !s.movie->warnings.join(" ").contains("Tag 63"),
              "Recognized producer/debug metadata still emitted unsupported-tag diagnostics");
        for (const auto &fixture : {"bad-product-info-short-demo.swf",
                                    "bad-product-info-trailing-demo.swf",
                                    "bad-debug-id-short-demo.swf",
                                    "bad-debug-id-trailing-demo.swf",
                                    "bad-script-limits-short-demo.swf",
                                    "bad-script-limits-trailing-demo.swf",
                                    "bad-set-tab-index-short-demo.swf",
                                    "bad-set-tab-index-trailing-demo.swf"}) {
            bool loaded = false;
            try {
                s.open(dir + "/" + fixture);
                loaded = s.movie != nullptr;
            } catch (...) {
            }
            // The reference logs the failed tag and keeps loading (tag_utils.rs:86-90),
            // so a fixed-size metadata envelope defect degrades to a warning.
            const auto message = std::string(fixture) + " rejected an invalid fixed-size tag payload instead of degrading like the reference";
            check(loaded, message.c_str());
        }
        s.open(dir + "/button-state-record-demo.swf");
        check(s.movie->buttonRecords.value(41).size() == 1 &&
                  (s.movie->buttonRecords.value(41).front().stateFlags & 0x09) == 0x09 &&
                  s.movie->buttonRecords.value(41).front().characterId == 1 &&
                  s.movie->buttonActionRecords.value(41).size() == 1,
              "DefineButton state records or trailing actions were not decoded");
        check(!s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Complete button records still emitted a partial-behavior warning");
        check(s.movie->buttonStateCharacter(41, 1) == 1 &&
                  s.movie->buttonStateCharacter(41, 4) == 1 &&
                  s.movie->buttonHitCharacter(41) == 1,
              "DefineButton state selection did not provide safe up/down/hit fallbacks");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "DefineButton up-state artwork was not rendered through the state selector");
        s.movie->setButtonVisualState(41, 4);
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "DefineButton visual state setter did not preserve safe fallback artwork");
        s.movie->setAllButtonVisualStates(2);
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "DefineButton visual state broadcast did not preserve safe fallback artwork");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 41 &&
                  s.movie->buttonAtPoint(0, {110.25, 110.5}, {650, 550}) == 41 &&
                  s.movie->buttonAtPoint(0, {10, 10}, {650, 550}) == 0,
              "DefineButton hit-state bounds did not map fractional display coordinates safely");
        s.open(dir + "/button2-render-records-demo.swf");
        const auto button2Render = s.movie->render(0, {650, 550});
        check(s.playable && s.movie->buttonRecords.value(107).size() == 2 &&
                  button2Render.pixelColor(110, 110) == QColor(55, 201, 235) &&
                  button2Render.pixelColor(190, 110) == QColor(240, 40, 40),
              "DefineButton2 did not render every matching state record at its depth and transform");
        s.open(dir + "/button2-per-instance-hover-state-demo.swf");
        QString hoveredButtonParent;
        QString hoveredButtonKey;
        const auto hoveredButton = s.movie->buttonAtPoint(
            0, {110, 110}, {650, 550}, nullptr, false,
            &hoveredButtonParent, &hoveredButtonKey);
        check(hoveredButton == 120 && !hoveredButtonKey.isEmpty(),
              "Button hit testing did not return the hovered placement identity");
        s.movie->setButtonInstanceVisualState(hoveredButtonKey, hoveredButton, 2);
        const auto perInstanceHover = s.movie->render(0, {650, 550});
        check(perInstanceHover.pixelColor(110, 110) == QColor(40, 220, 40) &&
                  perInstanceHover.pixelColor(310, 110) == QColor(240, 40, 40),
              "Hovering one placement changed the visual state of a sibling sharing its button definition");
        s.open(dir + "/button2-hit-transform-demo.swf");
        check(s.movie->buttonRecords.value(110).size() == 1 &&
                  s.movie->buttonAtPoint(0, {140, 130}, {650, 550}) == 110 &&
                  s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 0,
              "DefineButton2 hit testing ignored the hit-state record transform");
        s.open(dir + "/button2-multiple-hit-records-demo.swf");
        check(s.movie->buttonRecords.value(127).size() == 2 &&
                  s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 127,
              "Button2 hit testing stopped before a later valid hit-state record");
        s.open(dir + "/button2-hit-outline-demo.swf");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 126 &&
                  s.movie->buttonAtPoint(0, {135, 135}, {650, 550}) == 0,
              "Button hit testing accepted a point outside the authored shape outline");
        s.open(dir + "/button2-filter-record-demo.swf");
        check(s.movie->buttonRecords.value(101).size() == 1 &&
                  s.movie->buttonHitCharacter(101) == 1 &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Button2 filter-list state record was not decoded safely");
        s.open(dir + "/button2-filter-order-demo.swf");
        check(s.movie->buttonRecords.value(107).size() == 1 &&
                  s.movie->buttonRecords.value(107).front().blendMode == 3 &&
                  s.movie->buttonRecords.value(108).size() == 1 &&
                  s.movie->buttonRecords.value(108).front().blendMode == 3 &&
                  s.movie->buttonRecords.value(109).size() == 1 &&
                  s.movie->buttonRecords.value(109).front().blendMode == 3,
              "ButtonRecord2 filter operands shifted the following blend modes");
        s.open(dir + "/button2-unknown-filter-demo.swf");
        check(s.movie->buttonRecords.value(104).size() == 1 &&
                  s.movie->buttonHitCharacter(104) == 1,
              "Button2 unknown filter tail discarded a valid state record");
        s.open(dir + "/button2-filter-overflow-demo.swf");
        check(s.movie->buttonRecords.value(105).size() == 1 &&
                  s.movie->buttonHitCharacter(105) == 1,
              "Button2 filter-list overflow discarded a valid state record");
        s.open(dir + "/button2-color-overflow-demo.swf");
        check(s.movie->buttonRecords.value(106).size() == 1 &&
                  s.movie->buttonHitCharacter(106) == 1,
              "Button2 color-table overflow discarded a valid state record");
        s.open(dir + "/button2-partial-tail-demo.swf");
        check(s.movie->buttonRecords.value(102).size() == 1 &&
                  s.movie->buttonHitCharacter(102) == 1,
              "Button2 valid state was discarded with a malformed trailing record");
        s.open(dir + "/button2-empty-demo.swf");
        check(s.movie->buttonAssets.contains(103) &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Valid empty Button2 placeholder was reported as partial behavior");
        s.open(dir + "/button-state-nested-demo.swf");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 41,
              "Nested DefineButton hit-state bounds did not recurse through sprites");
        s.open(dir + "/button-state-truncated-demo.swf");
        check(s.movie->buttonRecords.value(42).isEmpty() && s.movie->buttonAssets.contains(42),
              "Truncated DefineButton state records were not rejected safely");
        s.open(dir + "/button-state-unterminated-demo.swf");
        check(s.movie->buttonRecords.value(43).size() == 1 &&
                  s.movie->buttonHitCharacter(43) == 1 &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Unterminated legacy DefineButton state was discarded");
        s.open(dir + "/display-list-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "Display-list demo not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Display-list demo placement was not rendered");
        check(s.movie->render(1, {650, 550}).pixelColor(110, 110) == QColor(24, 34, 52),
              "Display-list demo removal was not rendered");
        s.open(dir + "/bitmap-suite-demo.swf");
        check(s.playable && s.movie->images.size() == 3,
              "Bitmap suite demo did not load all lossless formats");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Bitmap suite demo did not render");
        s.open(dir + "/bitmap-jpeg-eoi-soi-demo.swf");
        check(s.playable && s.movie->images.value(13).size() == QSize(2, 2) &&
                  s.movie->images.value(14).size() == QSize(2, 2),
              "SWF JPEG EOI/SOI recovery did not decode both marker placements");
        s.open(dir + "/clipped-bitmap-demo.swf");
        check(s.playable && s.movie->timeline.frames.front().value(1).clipDepth == 2 &&
                  s.movie->timeline.frames.front().value(2).id == 10 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped bitmap fixture was not parsed or rendered");
        s.open(dir + "/transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(), "Transform demo not playable");
        const auto transform = s.movie->timeline.frames.front().value(1).matrix;
        check(transform.m11() > 1.9 && transform.m22() > 1.9 && transform.dx() > 49,
              "Transform demo matrix was not decoded");
        check(!s.movie->render(0, {650, 550}).isNull(), "Transform demo did not render");
        s.open(dir + "/matrix-field-order-demo.swf");
        const auto fieldOrder = s.movie->timeline.frames.front().value(1).matrix;
        check(s.playable && !s.movie->timeline.frames.empty(),
              "Matrix field-order demo not playable");
        check(fieldOrder.m11() == 2. && fieldOrder.m22() == 1. &&
                  fieldOrder.m12() == 0.5 && fieldOrder.m21() == -0.25,
              "Matrix rotate/skew coefficients were not mapped to their axis slots");
        check(!s.movie->render(0, {650, 550}).isNull(), "Matrix field-order demo did not render");
        s.open(dir + "/skew-x-only-demo.swf");
        const auto skewX = s.movie->timeline.frames.front().value(1).matrix;
        check(s.playable && skewX.m12() == 0. && skewX.m21() == 0.75,
              "Skew-only placement leaned the wrong axis");
        s.open(dir + "/placeobject3-demo.swf");
        check(s.playable && s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "PlaceObject3 basic placement was not rendered");
        s.open(dir + "/placeobject3-metadata-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).className == "DemoSprite" &&
                  s.movie->timeline.frames.front().value(1).image &&
                  s.movie->timeline.frames.front().value(1).cacheAsBitmap &&
                  s.movie->timeline.frames.front().value(1).blendMode == 2 &&
                  s.movie->timeline.frames.front().value(1).filterCount == 0,
              "PlaceObject3 advanced metadata was not retained");
        s.open(dir + "/placeobject3-image-character-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).id == 1 &&
                  s.movie->timeline.frames.front().value(1).image &&
                  s.movie->timeline.frames.front().value(1).className.isEmpty(),
              "PlaceObject3 HasImage with HasCharacterID consumed a class name");
        s.open(dir + "/placeobject3-image-class-demo.swf");
        check(s.movie && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).className == "DemoBitmap" &&
                  s.movie->timeline.frames.front().value(1).image,
              "PlaceObject3 HasImage without HasCharacterID missed the implied class name");
        s.open(dir + "/placeobject3-visibility-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).visible &&
                  s.movie->timeline.frames.front().value(1).opaqueBackground == QColor(1, 2, 3, 4),
              "PlaceObject3 visibility/opaque-background fields were not decoded");
        s.movie->invalidatePlacementCache();
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Placement cache invalidation made the movie unrenderable");
        s.open(dir + "/placeobject3-filter-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).filterCount == 1 &&
                  s.movie->timeline.frames.front().value(1).filterData.size() == 11 &&
                  s.movie->warnings.join(" ").indexOf("Truncated PlaceObject3 filter") < 0,
              "PlaceObject3 filter payload was not retained safely");
        s.open(dir + "/placeobject3-variable-filters-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).filterCount == 2 &&
                  s.movie->timeline.frames.front().value(1).filterData.size() == 47 &&
                  !s.movie->render(0, {650, 550}).isNull() &&
                  s.movie->warnings.join(" ").indexOf("Unsupported PlaceObject3 filter") < 0,
              "PlaceObject3 variable filter payload was not bounded correctly");
        s.open(dir + "/blend-mode-demo.swf");
        check(s.playable && s.movie->timeline.frames.front().value(2).blendMode == 3 &&
                  s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(51, 71, 51),
              "PlaceObject3 blend mode was not preserved");
        s.open(dir + "/multi-depth-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "Multi-depth demo not playable");
        const auto firstDepth = s.movie->render(0, {650, 550});
        const auto secondDepth = s.movie->render(1, {650, 550});
        check(firstDepth.pixelColor(60, 60) == QColor(55, 201, 235) &&
                  firstDepth.pixelColor(260, 60) == QColor(235, 90, 55),
              "Multi-depth demo placements were not rendered");
        check(secondDepth.pixelColor(60, 60) == QColor(24, 34, 52) &&
                  secondDepth.pixelColor(260, 60) == QColor(235, 90, 55),
              "Multi-depth demo selective removal failed");
        s.open(dir + "/alpha-transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(), "Alpha transform demo not playable");
        check(std::abs(s.movie->timeline.frames.front().value(1).alpha - .5) < .01,
              "Alpha transform demo opacity was not decoded");
        s.open(dir + "/alpha-add-transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(),
              "Alpha-add transform demo was not playable");
        const auto alphaAddImage = s.movie->render(0, {650, 550});
        check(alphaAddImage.pixelColor(110, 110) == QColor(255, 242, 255),
              "CXFORMWITHALPHA additive alpha was not applied during rendering");
        s.open(dir + "/color-transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(),
              "Color transform demo was not playable");
        const auto &colorPlacement = s.movie->timeline.frames.front().value(1);
        check(std::abs(colorPlacement.colorMul.x() - .5) < .01 &&
                  std::abs(colorPlacement.colorMul.y() - 1.) < .01 &&
                  std::abs(colorPlacement.colorAdd.x() - 32.) < .01,
              "RGB color transform was not decoded");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(60, 201, 235),
              "RGB color transform was not applied during rendering");
        s.open(dir + "/gradient-demo.swf");
        check(s.playable && !s.movie->render(0, {650, 550}).isNull(),
              "Gradient fill demo was not playable or renderable");
        s.open(dir + "/clipped-bitmap-fill-demo.swf");
        const auto clippedBitmapImage = s.movie->render(0, {650, 550});
        check(s.playable && s.movie->warnings.join(" ").indexOf("Clipped bitmap") < 0 &&
                  clippedBitmapImage.pixelColor(110, 110) == QColor(60, 201, 235) &&
                  clippedBitmapImage.pixelColor(160, 110) == QColor(60, 201, 235),
              "Clipped bitmap fill color transform or cache reuse failed");
        s.open(dir + "/gradient-flags-demo.swf");
        check(s.playable && s.movie->warnings.join(" ").indexOf("gradient interpolation") < 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Gradient flag edge case was not playable");
        s.open(dir + "/mask-demo.swf");
        check(s.playable && s.movie->timeline.frames.front().value(1).clipDepth == 2 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Display-list mask demo was not playable or renderable");
        s.open(dir + "/nested-mask-demo.swf");
        check(s.playable && s.movie->sprites.contains(70) &&
                  s.movie->sprites[70].frames.front().value(1).clipDepth == 2 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Nested display-list mask demo was not playable or renderable");
        s.open(dir + "/animated-mask-demo.swf");
        check(s.playable && s.movie->swf.frames == 2 && s.movie->sprites.contains(80) &&
                  s.movie->sprites[80].frames.size() == 2 &&
                  s.movie->sprites[80].frames[0].value(1).clipDepth == 2 &&
                  !s.movie->render(0, {650, 550}).isNull() &&
                  !s.movie->render(1, {650, 550}).isNull(),
              "Animated display-list mask demo was not playable or renderable");
        s.open(dir + "/interaction-display-demo.swf");
        check(s.playable && s.movie->sprites.contains(90) &&
                  s.movie->sprites[90].frames.front().value(1).clipDepth == 2 &&
                  s.movie->sprites[90].frames.front().value(1).matrix.m11() > 1.9 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Combined interaction display fixture was not parsed or rendered");
        s.open(dir + "/morph-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Morph-shape interpolation"),
              "Morph-shape limitation was not reported deterministically");
        s.open(dir + "/bad-abc-demo.swf");
        check(!s.playable && s.paused && !s.movie->warnings.isEmpty(),
              "Malformed ABC demo was accepted as playable");
        s.open(dir + "/avm1-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Unsupported frame-script action"),
              "AVM1 demo was not rejected explicitly");
        s.open(dir + "/avm1-push-double-demo.swf");
        const auto avm1Double = s.avm1GlobalProperty("swfDouble");
        check(s.playable && std::get_if<double>(&avm1Double) &&
                  std::get<double>(avm1Double) == 1.5,
              "AVM1 ActionPush DOUBLE did not decode the SWF word order");
        s.open(dir + "/avm1-get-url2-demo.swf");
        const auto avm1AfterGetURL2 = s.avm1GlobalProperty("afterGetURL2");
        check(s.playable && std::get_if<double>(&avm1AfterGetURL2) &&
                  std::get<double>(avm1AfterGetURL2) == 7.,
              "AVM1 GetURL2 did not consume one flag byte and continue offline");
        s.open(dir + "/avm1-fscommand-fullscreen-demo.swf");
        const auto fsCommandFullScreen = s.takeFullScreenRequest();
        check(s.playable && fsCommandFullScreen && *fsCommandFullScreen &&
                  !s.takeFullScreenRequest(),
              "AVM1 GetURL FSCommand fullscreen did not produce one host request");
        s.open(dir + "/avm1-wait-frame-demo.swf");
        const auto avm1WaitFrame2Result = s.avm1GlobalProperty("waitFrame2Result");
        check(s.playable && std::get_if<double>(&avm1WaitFrame2Result) &&
                  std::get<double>(avm1WaitFrame2Result) == 7.,
              "AVM1 WaitForFrame2 did not consume its frame target from the runtime stack");
        const auto waitFrameBlocks = s.movie->timeline.frameScripts.value(0);
        const auto waitFrameRecords = waitFrameBlocks.isEmpty()
                                          ? QVector<nsr::ActionRecord>{}
                                          : nsr::Movie::decodeActionRecords(
                                                waitFrameBlocks.front(), s.movie->swf.version);
        const auto strictMode = std::find_if(waitFrameRecords.cbegin(), waitFrameRecords.cend(),
                                             [](const auto &record) {
                                                 return record.opcode == 0x89;
                                             });
        check(strictMode != waitFrameRecords.cend() && strictMode->payload.size() == 1 &&
                  std::next(strictMode) != waitFrameRecords.cend() &&
                  std::next(strictMode)->offset == strictMode->offset + 4,
              "AVM1 StrictMode did not consume its one-byte flag before the next record");
        for (const auto *malformedAction : {
                 "avm1-bad-wait-frame2-operands-demo.swf",
                 "avm1-bad-wait-frame-operands-demo.swf",
                 "avm1-bad-goto-frame-operands-demo.swf",
                 "avm1-bad-get-url-operands-demo.swf",
                 "avm1-bad-get-url-extra-operands-demo.swf",
                 "avm1-bad-strict-mode-operands-demo.swf",
                 "avm1-bad-strict-mode-empty-operands-demo.swf",
                 "avm1-bad-set-target-operands-demo.swf",
                 "avm1-bad-set-target-extra-operands-demo.swf",
                 "avm1-bad-goto-label-operands-demo.swf",
                 "avm1-bad-goto-label-extra-operands-demo.swf",
                 "avm1-bad-store-register-operands-demo.swf",
                 "avm1-bad-goto-frame-extra-operands-demo.swf",
                 "avm1-bad-store-register-extra-operands-demo.swf",
                 "avm1-bad-wait-frame-extra-operands-demo.swf",
                 "avm1-bad-wait-frame2-extra-operands-demo.swf"}) {
            s.open(dir + "/" + malformedAction);
            const auto blocks = s.movie->timeline.frameScripts.value(0);
            const auto records = blocks.isEmpty()
                                     ? QVector<nsr::ActionRecord>{}
                                     : nsr::Movie::decodeActionRecords(
                                           blocks.front(), s.movie->swf.version);
            check(!s.playable && s.paused && records.size() == 2 &&
                      records[1].opcode == 0x06 &&
                      records[1].offset == 3 + records[0].payload.size() &&
                      s.movie->warnings.join(" ").contains("Unsupported frame-script action"),
                  "Malformed AVM1 action width was accepted or shifted the next record");
        }
        for (const auto *malformedAction : {
                 "avm1-bad-get-url2-empty-operands-demo.swf",
                 "avm1-bad-get-url2-extra-operands-demo.swf",
                 "avm1-bad-jump-short-operands-demo.swf",
                 "avm1-bad-jump-extra-operands-demo.swf",
                 "avm1-bad-if-short-operands-demo.swf",
                 "avm1-bad-if-extra-operands-demo.swf"}) {
            s.open(dir + "/" + malformedAction);
            const auto blocks = s.movie->timeline.frameScripts.value(0);
            const auto records = blocks.isEmpty()
                                     ? QVector<nsr::ActionRecord>{}
                                     : nsr::Movie::decodeActionRecords(
                                           blocks.front(), s.movie->swf.version);
            const uint8_t expectedOpcode = QString::fromLatin1(malformedAction).contains(
                                               "get-url2")
                                               ? 0x9a
                                               : QString::fromLatin1(malformedAction).contains(
                                                     "jump")
                                                     ? 0x99
                                                     : 0x9d;
            const qsizetype actionIndex = expectedOpcode == 0x9d ? 1 : 0;
            const bool hasNextRecord = records.size() > actionIndex + 1;
            const auto actualOpcode = records.size() > actionIndex
                                          ? records[actionIndex].opcode
                                          : uint8_t(0xff);
            const auto actualNextOpcode = hasNextRecord ? records[actionIndex + 1].opcode
                                                        : uint8_t(0xff);
            const auto actualNextOffset = hasNextRecord ? records[actionIndex + 1].offset
                                                        : uint32_t(0xffffffff);
            const auto expectedNextOffset = records.size() > actionIndex
                                               ? records[actionIndex].offset + 3 +
                                                     records[actionIndex].payload.size()
                                               : uint32_t(0xffffffff);
            const bool malformedBoundaryPreserved =
                !s.playable && s.paused && records.size() == actionIndex + 2 &&
                actualOpcode == expectedOpcode && actualNextOpcode == 0x06 &&
                actualNextOffset == expectedNextOffset;
            const auto boundaryMessage =
                QString("Malformed AVM1 fixed-width action boundary: %1 records=%2 op=%3 next=%4 offset=%5 expected=%6 playable=%7 paused=%8")
                    .arg(QString::fromLatin1(malformedAction))
                    .arg(records.size()).arg(actualOpcode).arg(actualNextOpcode)
                    .arg(actualNextOffset).arg(expectedNextOffset)
                    .arg(s.playable).arg(s.paused).toStdString();
            check(malformedBoundaryPreserved, boundaryMessage.c_str());
        }
        s.open(dir + "/avm1-unknown-long-action-demo.swf");
        const auto unknownActionBlocks = s.movie->timeline.frameScripts.value(0);
        const auto unknownActionRecords = unknownActionBlocks.isEmpty()
                                              ? QVector<nsr::ActionRecord>{}
                                              : nsr::Movie::decodeActionRecords(
                                                    unknownActionBlocks.front());
        check(unknownActionRecords.size() == 2 &&
                  unknownActionRecords[0].opcode == 0x80 &&
                  unknownActionRecords[0].payload == QByteArray::fromHex("0607") &&
                  unknownActionRecords[1].opcode == 0x04 &&
                  unknownActionRecords[1].offset == 5,
              "Unknown AVM1 long action did not resume decoding at its declared end");
        check(s.movie->warnings.join(" ").contains(
                  "Unsupported AVM1 action 0x80 at offset 0"),
              "Unknown AVM1 action diagnostic omitted its opcode or byte offset");
        s.open(dir + "/avm1-unknown-short-action-demo.swf");
        const auto unknownShortBlocks = s.movie->timeline.frameScripts.value(0);
        const auto unknownShortRecords = unknownShortBlocks.isEmpty()
                                             ? QVector<nsr::ActionRecord>{}
                                             : nsr::Movie::decodeActionRecords(
                                                   unknownShortBlocks.front());
        nsr::AvmSession unknownShortProbe;
        check(unknownShortRecords.size() == 2 &&
                  unknownShortRecords[0].opcode == 0x02 &&
                  unknownShortRecords[0].payload.isEmpty() &&
                  unknownShortRecords[1].opcode == 0x06 &&
                  unknownShortRecords[1].offset == 1 &&
                  !unknownShortProbe.executeActionRecords(unknownShortRecords),
              "Unknown AVM1 short action failed one-byte framing or stop-on-unknown behavior");
        s.open(dir + "/avm1-toggle-quality-boundary-demo.swf");
        const auto toggleQualityBlocks = s.movie->timeline.frameScripts.value(0);
        nsr::AvmSession toggleQualityProbe;
        const auto toggleQualityRecords = toggleQualityBlocks.isEmpty()
                                              ? QVector<nsr::ActionRecord>{}
                                              : nsr::Movie::decodeActionRecords(
                                                    toggleQualityBlocks.front(), 3);
        check(s.playable && !toggleQualityRecords.isEmpty() &&
                  toggleQualityProbe.executeActionRecords(toggleQualityRecords) &&
                  toggleQualityRecords.size() == 3 &&
                  toggleQualityRecords[0].opcode == 0x08 &&
                  toggleQualityRecords[1].opcode == 0x04 &&
                  toggleQualityRecords[2].opcode == 0x07,
              "Known AVM1 ToggleQuality action stopped execution before the next action");
        {
            // A half-pixel edge makes the direct-session High/Low coverage
            // difference visible; worker captures scale the physical viewport.
            const bool pointSamplingOverride = qEnvironmentVariableIsSet(
                "NSR_DISABLE_ANTIALIASING");
            const auto previousPointSamplingValue = qgetenv("NSR_DISABLE_ANTIALIASING");
            qunsetenv("NSR_DISABLE_ANTIALIASING");
            nsr::AvmSession quality;
            quality.open(dir + "/avm1-button-toggle-quality-demo.swf");
            const auto scaleFactor = nsr::workerDefaultScaleFactor;
            quality.resolution = nsr::workerViewportForScale({650, 550}, scaleFactor);
            quality.resume();
            const auto samples = [&quality] {
                return quality.debugScalarState().value("avm1.player.quality_samples").toInt();
            };
            const auto input = [&quality, scaleFactor](const QString &event, bool pressed) {
                const auto point =
                    nsr::workerInputPointForScale(QPointF(110, 110), scaleFactor);
                quality.enqueueInput({event, point.x(), point.y(), pressed});
                quality.advance(0.);
            };
            input("mousemove", false);
            const auto high = quality.renderFrame(quality.resolution);
            check(samples() == 4,
                  "Button ToggleQuality fixture did not start at High quality");
            const auto before = quality.renderRevision;
            input("mouse", true);
            const auto low = quality.renderFrame(quality.resolution);
            check(samples() == 1 && quality.renderRevision != before &&
                      high.size() == quality.resolution,
                  "Button ToggleQuality did not update the physical-resolution capture");
            check(low.size() == quality.resolution &&
                      low.pixelColor(226, 270) == QColor(55, 201, 235) &&
                      low.pixelColor(316, 270) == QColor(24, 34, 52),
                  "Low-quality ToggleQuality did not retain one sample per physical pixel");
            input("mouse", false);
            check(samples() == 1 && quality.renderFrame(quality.resolution) == low,
                  "Button release changed quality without an authored action");
            input("mouse", true);
            check(samples() == 4 && quality.renderFrame(quality.resolution) == high,
                  "Second ToggleQuality press did not restore High coverage");
            quality.open(dir + "/avm1-quality-toggle-circle-demo.swf");
            quality.resolution = nsr::workerViewportForScale({500, 350}, scaleFactor);
            quality.resume();
            const auto circleLow = quality.renderFrame(quality.resolution);
            check(samples() == 1,
                  "Curved ToggleQuality fixture did not start at Low quality");
            const auto qualityPoint = nsr::workerInputPointForScale(QPointF(455, 7), scaleFactor);
            quality.enqueueInput({"mousemove", qualityPoint.x(), qualityPoint.y(), false});
            quality.advance(0.);
            quality.enqueueInput({"mouse", qualityPoint.x(), qualityPoint.y(), true});
            quality.advance(0.);
            quality.enqueueInput({"mouse", qualityPoint.x(), qualityPoint.y(), false});
            quality.advance(0.);
            const auto circleHigh = quality.renderFrame(quality.resolution);
            check(samples() == 4 && circleHigh != circleLow,
                  "Curved ToggleQuality fixture did not distinguish Low's 2x2 grid from High's 4x4 grid");
            quality.open(dir + "/avm1-stage-quality-properties-demo.swf");
            quality.resolution = {650, 550};
            quality.resume();
            for (const auto expected : {1, 2, 0, 2, 0, 1, 0, 0, 2}) {
                check(nsr::avmNumber(quality.avm1GlobalProperty("numericQuality")) == expected &&
                          nsr::avmNumber(quality.avm1GlobalProperty("memberHigh")) == expected &&
                          nsr::avmTruthy(quality.avm1GlobalProperty("readQuality")) &&
                          nsr::avmTruthy(quality.avm1GlobalProperty("namedQuality")),
                      "AVM1 quality properties disagreed across target, member or variable access");
                quality.advanceFrames(1);
            }
            quality.movie->stageQuality->set(nsr::StageQuality::High16x16Linear);
            quality.movie->stageQuality->toggle();
            quality.pause();
            const auto qualityState = tmp.path() + "/quality.nsstate";
            quality.save(qualityState);
            nsr::AvmSession reloaded;
            reloaded.restore(qualityState);
            check(reloaded.debugScalarState().value("avm1.player.quality_samples").toInt() == 1 &&
                      reloaded.debugScalarState().value("avm1.player.quality_linear").toInt() == 0,
                  "Low stage quality did not survive a saved state");
            reloaded.movie->stageQuality->toggle();
            check(reloaded.debugScalarState().value("avm1.player.quality_samples").toInt() == 16 &&
                      reloaded.debugScalarState().value("avm1.player.quality_linear").toInt() == 1,
                  "A restored ToggleQuality lost its exact 16x16 Linear return mode");
            if (pointSamplingOverride)
                qputenv("NSR_DISABLE_ANTIALIASING", previousPointSamplingValue);
            else
                qunsetenv("NSR_DISABLE_ANTIALIASING");
        }
        s.open(dir + "/unknown-tag-payload-boundary-demo.swf");
        check(s.movie->background == QColor(0x12, 0x34, 0x56),
              "Unknown SWF tag payload was not skipped at its declared boundary");
        // The reference's decode_tags stops at a tag longer than the remaining
        // slice but keeps the decoded prefix (tag_utils.rs:74-80), so the
        // truncated unknown tag degrades to a load instead of a rejection.
        bool truncatedUnknownTagLoaded = false;
        try {
            s.open(dir + "/truncated-unknown-tag-demo.swf");
            truncatedUnknownTagLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(truncatedUnknownTagLoaded,
              "Truncated unknown SWF tag rejected the movie instead of keeping the prefix like the reference");
        s.open(dir + "/opaque-tag-before-doaction-demo.swf");
        const auto afterOpaque253 = s.avm1GlobalProperty("afterOpaque253");
        check(s.playable && s.movie->opaqueTags.value(253).size() == 1 &&
                  std::get_if<double>(&afterOpaque253) &&
                  std::get<double>(afterOpaque253) == 253.,
              "Opaque producer tag 253 shifted or swallowed the following DoAction tag");
        s.open(dir + "/avm1-truncated-unknown-action-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Unsupported frame-script action"),
              "Truncated unknown AVM1 long action was accepted");
        s.open(dir + "/avm1-main-scene-demo.swf");
        const auto avm1Answer = s.avm1GlobalProperty("answer");
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game && s.tick == 2 &&
                  s.movie->frameForLabel("remember") == std::optional<uint64_t>(4) &&
                  std::get_if<double>(&avm1Answer) && std::get<double>(avm1Answer) == 3.,
              "AVM1 loader did not evaluate CallFunction/ConstantPool or resolve Main scene entry");
        s.open(dir + "/avm1-navigation-entry-demo.swf");
        const auto destinationEntered = s.avm1GlobalProperty("destinationEntered");
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game &&
                  s.tick == 1 && std::get_if<double>(&destinationEntered) &&
                  std::get<double>(destinationEntered) == 9.,
              "AVM1 frame navigation did not execute the destination DoAction before stopping");
        s.open(dir + "/avm1-startup-seek-clock-demo.swf");
        const auto startupSeekRootValue = s.avm1GlobalProperty("_root");
        const auto startupSeekRoot = std::get_if<nsr::AvmObjectPtr>(&startupSeekRootValue);
        const auto startupSeekChild = startupSeekRoot && *startupSeekRoot
                                          ? (*startupSeekRoot)->childAt(0)
                                          : nsr::AvmObjectPtr{};
        check(s.playable && !s.paused && s.tick == 4 && startupSeekRoot && *startupSeekRoot &&
                  nsr::avmNumber((*startupSeekRoot)->get("currentFrame")) == 5.,
              "Startup GotoFrame did not preserve the selected root frame");
        check(startupSeekChild &&
                  nsr::avmNumber(startupSeekChild->get("currentFrame")) == 1.,
              "Startup GotoFrame advanced a newly placed child before its first real tick");
        s.advance(1. / (s.movie->swf.fps * s.speed));
        check(s.tick == 5 &&
                  nsr::avmNumber((*startupSeekRoot)->get("currentFrame")) == 6.,
              "The initial frame-zero refresh rewound the startup root clock");
        check(nsr::avmNumber(startupSeekChild->get("currentFrame")) == 2.,
              "The initial frame-zero refresh rewound the startup child clock");
        s.open(dir + "/avm1-goto-frame-stop-demo.swf");
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game &&
                  s.tick == 2,
              "AVM1 GotoFrame skipped the destination frame's Stop action");
        s.open(dir + "/avm1-goto-frame-action-stops-demo.swf");
        const auto stoppedGotoRootValue = s.avm1GlobalProperty("_root");
        const auto stoppedGotoRoot = std::get_if<nsr::AvmObjectPtr>(&stoppedGotoRootValue);
        check(s.playable && s.paused && s.tick == 2 && stoppedGotoRoot && *stoppedGotoRoot &&
                  nsr::avmNumber((*stoppedGotoRoot)->get("currentFrame")) == 3.,
              "SWF3 ActionGotoFrame did not stop at a destination without a Stop script");
        s.open(dir + "/avm1-stop-boundary-demo.swf");
        s.resume();
        s.advance(.25);
        check(s.paused && s.tick == 2,
              "AVM1 stopped navigation consumed additional elapsed frames");
        s.open(dir + "/avm1-stopped-root-play-resume-placement-demo.swf");
        const double resumedPlacementOriginalSpeed = s.speed;
        s.speed = 1.;
        s.resolution = {650, 550};
        for (int frame = 0; frame < 6; ++frame)
            s.advance(frameSecondsAt30Fps + 0.0001);
        const auto resumedPlacementRootValue = s.avm1GlobalProperty("_root");
        const auto resumedPlacementRoot = std::get_if<nsr::AvmObjectPtr>(
            &resumedPlacementRootValue);
        check(resumedPlacementRoot && *resumedPlacementRoot &&
                  nsr::avmNumber((*resumedPlacementRoot)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*resumedPlacementRoot)->get("playing")),
              "The stopped-root button fixture did not park on its Play frame");
        s.enqueueInput({"mousemove", 20., 20., false, 0});
        s.enqueueInput({"mouse", 20., 20., true, 0});
        s.enqueueInput({"mouse", 20., 20., false, 0});
        s.advance(0.);
        const auto resumedPlacementState = s.debugScalarState();
        check(nsr::avmNumber((*resumedPlacementRoot)->get("currentFrame")) == 1. &&
                  nsr::avmTruthy((*resumedPlacementRoot)->get("playing")) &&
                  !resumedPlacementState.contains(
                      QStringLiteral("avm1.clip._root.newGame#33.characterId")),
              "Play advanced the stopped root before another player frame and exposed button 56");
        s.advance(frameSecondsAt30Fps + 0.0001);
        const auto resumedPlacementAfterFrame = s.debugScalarState();
        check(nsr::avmNumber((*resumedPlacementRoot)->get("currentFrame")) == 2.,
              "The root did not advance exactly one frame after Play");
        check(nsr::avmNumber((*resumedPlacementRoot)->get("resumeButton")) == 55.,
              "The first player frame after Play did not run the frame-2 marker action");
        check(resumedPlacementAfterFrame.value(
                  QStringLiteral("avm1.clip._root.newGame#33.characterId")).toDouble() == 55.,
              "The first player frame after Play did not place button 55 at the New Game slot");
        s.speed = resumedPlacementOriginalSpeed;
        s.open(dir + "/avm1-branch-end-demo.swf");
        const auto branchEndScript = s.movie->timeline.frameScripts.value(0);
        const auto branchEndActions = branchEndScript.isEmpty()
                                          ? QVector<nsr::ActionRecord>{}
                                          : nsr::Movie::decodeActionRecords(
                                                branchEndScript.front(), s.movie->swf.version);
        check(s.playable && !s.paused && branchEndActions.size() == 2 &&
                  branchEndActions[1].vmInstruction.opcode == nsr::VmOpcode::BranchIf &&
                  branchEndActions[1].vmInstruction.branchTarget == nsr::VmBranchTarget::End,
              "AVM1 conditional branch to the action terminator was rejected");
        const auto checkAvm1StringZeroBranch = [&s, &dir](int version,
                                                          double expectedResult) {
            s.open(dir + QString("/avm1-if-string-zero-swf%1-demo.swf").arg(version));
            const auto result = s.avm1GlobalProperty("ifResult");
            const auto scripts = s.movie->timeline.frameScripts.value(0);
            const auto records = scripts.isEmpty()
                                     ? QVector<nsr::ActionRecord>{}
                                     : nsr::Movie::decodeActionRecords(
                                           scripts.front(), s.movie->swf.version);
            const auto branch = std::find_if(
                records.cbegin(), records.cend(), [](const nsr::ActionRecord &record) {
                    return record.vmInstruction.opcode == nsr::VmOpcode::BranchIf;
                });
            return s.playable && s.movie->swf.version == version &&
                   std::get_if<double>(&result) && std::get<double>(result) == expectedResult &&
                   branch != records.cend() &&
                   branch->vmInstruction.branchTarget == nsr::VmBranchTarget::End;
        };
        check(checkAvm1StringZeroBranch(4, 1.),
              "AVM1 ActionIf SWF 4 string truthiness/branch failed");
        check(checkAvm1StringZeroBranch(6, 1.),
              "AVM1 ActionIf SWF 6 string truthiness/branch failed");
        check(checkAvm1StringZeroBranch(7, 0.),
              "AVM1 ActionIf SWF 7 string truthiness/branch failed");
        // Adobe defines the branch offset domain but not targets before the
        // action block start (swf-spec-19.txt:2195-2197); the reference
        // underflows its seek there, so NSR refuses the movie gracefully.
        s.close();
        bool branchRejected = false;
        try {
            s.open(dir + "/avm1-branch-recovery-demo.swf");
        } catch (const std::exception &) {
            branchRejected = true;
        }
        check(branchRejected && !s.playable,
              "AVM1 out-of-range branches were not refused");
        s.open(dir + "/avm1-branch-mid-record-demo.swf");
        const auto midRecordScript = s.movie->timeline.frameScripts.value(0);
        const auto midRecordActions = midRecordScript.isEmpty()
                                          ? QVector<nsr::ActionRecord>{}
                                          : nsr::Movie::decodeActionRecords(
                                                midRecordScript.front(), s.movie->swf.version);
        check(!s.playable && s.paused && midRecordActions.size() == 3 &&
                  midRecordActions[0].opcode == 0x99 &&
                  midRecordActions[0].vmInstruction.opcode == nsr::VmOpcode::Jump &&
                  midRecordActions[0].vmInstruction.branchTarget == nsr::VmBranchTarget::Invalid &&
                  midRecordActions[1].opcode == 0x96 &&
                  midRecordActions[1].offset == 5 &&
                  midRecordActions[2].opcode == 0x06 &&
                  midRecordActions[2].offset == 16,
              "AVM1 branch into an operand did not stop while preserving decoded records");
        s.open(dir + "/avm1-child-stop-demo.swf");
        check(s.playable && !s.paused,
              "A nested AVM1 Stop action incorrectly stopped the root playhead");
        s.open(dir + "/avm1-child-navigation-demo.swf");
        const auto childNavRootValue = s.avm1GlobalProperty("_root");
        const auto childNavRoot = std::get_if<nsr::AvmObjectPtr>(&childNavRootValue);
        const auto childNavValue = childNavRoot && *childNavRoot
                                       ? (*childNavRoot)->get("clip")
                                       : nsr::AvmValue(std::monostate{});
        const auto childNav = std::get_if<nsr::AvmObjectPtr>(&childNavValue);
        const auto childNavFrame = childNav && *childNav
                                       ? (*childNav)->get("currentFrame")
                                       : nsr::AvmValue(std::monostate{});
        check(s.playable && childNav && *childNav &&
                  std::get_if<double>(&childNavFrame) &&
                  std::get<double>(childNavFrame) == 2. &&
                  !nsr::avmTruthy((*childNav)->get("playing")),
              "AVM1 child gotoAndStop did not resolve and stop at its local frame label");
        const auto childNavigationDebug = s.debugScalarState();
        check(childNavigationDebug.value("avm1.clip._root.clip.currentFrame").toDouble() == 2. &&
                  !s.debugStateDigest().isEmpty(),
              "AVM1 named-clip state was absent from worker debug telemetry");
        s.open(dir + "/avm1-child-navigation-play-demo.swf");
        const auto childPlayRootValue = s.avm1GlobalProperty("_root");
        const auto childPlayRoot = std::get_if<nsr::AvmObjectPtr>(&childPlayRootValue);
        const auto childPlayValue = childPlayRoot && *childPlayRoot
                                        ? (*childPlayRoot)->get("clip")
                                        : nsr::AvmValue(std::monostate{});
        const auto childPlay = std::get_if<nsr::AvmObjectPtr>(&childPlayValue);
        const auto childPlayFrame = childPlay && *childPlay
                                        ? (*childPlay)->get("currentFrame")
                                        : nsr::AvmValue(std::monostate{});
        check(s.playable && childPlay && *childPlay &&
                  std::get_if<double>(&childPlayFrame) &&
                  std::get<double>(childPlayFrame) == 3. &&
                  nsr::avmTruthy((*childPlay)->get("playing")),
              "AVM1 child gotoAndPlay did not select its requested local frame");
        s.open(dir + "/avm1-button-action-queue-frame-order-demo.swf");
        s.resolution = {650, 550};
        s.resume();
        s.advance(0.034);
        s.enqueueInput({"mouse", 20, 20, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 20, 20, false});
        s.advance(0.);
        const auto buttonActionQueueRootValue = s.avm1GlobalProperty("_root");
        const auto buttonActionQueueRoot = std::get_if<nsr::AvmObjectPtr>(
            &buttonActionQueueRootValue);
        // This movie writes a plain variable named x, independent of _x.
        const auto buttonActionQueueOrder = s.avm1GlobalProperty("x");
        const auto buttonActionQueueFailure =
            "AVM1 button action queue order mismatch (x=" +
            nsr::avmString(buttonActionQueueOrder).toStdString() +
            ", playing=" +
            (buttonActionQueueRoot && *buttonActionQueueRoot
                 ? nsr::avmString((*buttonActionQueueRoot)->get("playing")).toStdString()
                 : std::string("missing")) + ")";
        check(buttonActionQueueRoot && *buttonActionQueueRoot &&
                  nsr::avmNumber(buttonActionQueueOrder) == 123. &&
                  !nsr::avmTruthy((*buttonActionQueueRoot)->get("playing")),
              buttonActionQueueFailure.c_str());
        s.open(dir + "/avm1-button-navigation-same-frame-demo.swf");
        s.resolution = {650, 550};
        s.resume();
        const auto buttonNavBefore = s.renderFrame({650, 550});
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 110, 110, false});
        s.advance(0.);
        const auto buttonNavAfter = s.renderFrame({650, 550});
        const auto buttonNavRootValue = s.avm1GlobalProperty("_root");
        const auto buttonNavRoot = std::get_if<nsr::AvmObjectPtr>(&buttonNavRootValue);
        const auto buttonNavRoomValue = buttonNavRoot && *buttonNavRoot
                                            ? (*buttonNavRoot)->get("room")
                                            : nsr::AvmValue(std::monostate{});
        const auto buttonNavRoom = std::get_if<nsr::AvmObjectPtr>(&buttonNavRoomValue);
        const auto buttonNavFrame = buttonNavRoom && *buttonNavRoom
                                        ? (*buttonNavRoom)->get("currentFrame")
                                        : nsr::AvmValue(std::monostate{});
        check(buttonNavBefore.pixelColor(20, 20) == QColor(220, 40, 40) &&
              buttonNavAfter.pixelColor(20, 20) == QColor(40, 200, 60) &&
              buttonNavRoom && *buttonNavRoom &&
              std::holds_alternative<double>(buttonNavFrame) &&
              std::get<double>(buttonNavFrame) == 3. &&
              s.tick == 0,
              "AVM1 button navigation applied its destination frame in the display pass that was "
              "still current, so a render before the next tick never kept the previous frame\'s "
              "placements");
        s.open(dir + "/avm1-navigation-destination-frame-script-demo.swf");
        s.resolution = {650, 550};
        s.resume();
        const auto scriptNavBefore = s.renderFrame({650, 550});
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 110, 110, false});
        s.advance(0.);
        const auto scriptNavAfter = s.renderFrame({650, 550});
        const auto scriptNavRootValue = s.avm1GlobalProperty("_root");
        const auto scriptNavRoot = std::get_if<nsr::AvmObjectPtr>(&scriptNavRootValue);
        const auto scriptNavRoomValue = scriptNavRoot && *scriptNavRoot
                                            ? (*scriptNavRoot)->get("room2")
                                            : nsr::AvmValue(std::monostate{});
        const auto scriptNavRoom = std::get_if<nsr::AvmObjectPtr>(&scriptNavRoomValue);
        const auto scriptNavFrame = scriptNavRoom && *scriptNavRoom
                                        ? (*scriptNavRoom)->get("currentFrame")
                                        : nsr::AvmValue(std::monostate{});
        check(scriptNavBefore.pixelColor(20, 20) == QColor(220, 40, 40) &&
              scriptNavAfter.pixelColor(20, 20) == QColor(40, 40, 220) &&
              scriptNavRoom && *scriptNavRoom &&
              std::holds_alternative<double>(scriptNavFrame) &&
              std::get<double>(scriptNavFrame) == 3. &&
              s.tick == 0,
              "AVM1 navigation into a frame whose entry action navigates this clip "
              "further kept the intermediate frame's placements in the renderer; the "
              "destination entry script must run in the same pass that installs its "
              "placements, before the frame can reach the display surface");
        s.open(dir + "/avm1-navigation-room-manager-demo.swf");
        s.resolution = {650, 550};
        s.resume();
        const auto leakNavBefore = s.renderFrame({650, 550});
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 110, 110, false});
        s.advance(0.);
        const auto leakNavAfter = s.renderFrame({650, 550});
        const auto leakNavRootValue = s.avm1GlobalProperty("_root");
        const auto leakNavRoot = std::get_if<nsr::AvmObjectPtr>(&leakNavRootValue);
        const auto leakNavRoomValue = leakNavRoot && *leakNavRoot
                                          ? (*leakNavRoot)->get("room3")
                                          : nsr::AvmValue(std::monostate{});
        const auto leakNavRoom = std::get_if<nsr::AvmObjectPtr>(&leakNavRoomValue);
        const auto leakNavRopeValue = leakNavRoom && *leakNavRoom
                                          ? (*leakNavRoom)->get("rope")
                                          : nsr::AvmValue(std::monostate{});
        const auto leakNavRope = std::get_if<nsr::AvmObjectPtr>(&leakNavRopeValue);
        const auto leakNavEntered = leakNavRoom && *leakNavRoom
                                        ? (*leakNavRoom)->get("entered")
                                        : nsr::AvmValue(std::monostate{});
        check(leakNavBefore.pixelColor(20, 20) == QColor(220, 40, 40) &&
              leakNavAfter.pixelColor(20, 20) == QColor(40, 40, 220) &&
              leakNavRoom && *leakNavRoom &&
              std::holds_alternative<double>(leakNavEntered) &&
              std::get<double>(leakNavEntered) == 1. &&
              leakNavRope && *leakNavRope &&
              !(*leakNavRope)->contains("leak") &&
              s.tick == 0,
              "AVM1 navigation ran the room manager DoAction of a non-destination "
              "frame inside the navigated subtree (leo56's generator-room pattern "
              "that froze _root.a.seil to its taken frame at room entry): only the "
              "navigated clip's destination entry script may run in the navigation "
              "pass, so the inner clip's age-based manager variable must stay "
              "undefined while the destination marker reaches 1");
        s.open(dir + "/avm1-button-seek-removed-child-entry-demo.swf");
        s.resolution = {650, 550};
        s.resume();
        s.advance(1. / (s.movie->swf.fps * s.speed));
        const auto removedReentryRootValue = s.avm1GlobalProperty("_root");
        const auto removedReentryRoot = std::get_if<nsr::AvmObjectPtr>(
            &removedReentryRootValue);
        const auto removedReentryBoxValue = removedReentryRoot && *removedReentryRoot
                                                ? (*removedReentryRoot)->get("box")
                                                : nsr::AvmValue(std::monostate{});
        const auto removedReentryBox = std::get_if<nsr::AvmObjectPtr>(
            &removedReentryBoxValue);
        const auto removedReentryOldValue = removedReentryBox && *removedReentryBox
                                                ? (*removedReentryBox)->get("t")
                                                : nsr::AvmValue(std::monostate{});
        const auto removedReentryOld = std::get_if<nsr::AvmObjectPtr>(
            &removedReentryOldValue);
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 110, 110, false});
        s.advance(0.);
        const auto removedReentryFreshValue = removedReentryBox && *removedReentryBox
                                                  ? (*removedReentryBox)->get("t")
                                                  : nsr::AvmValue(std::monostate{});
        const auto removedReentryFresh = std::get_if<nsr::AvmObjectPtr>(
            &removedReentryFreshValue);
        const auto removedReentryBoxFrame = removedReentryBox && *removedReentryBox
                                                ? (*removedReentryBox)->get("currentFrame")
                                                : nsr::AvmValue(std::monostate{});
        check(!removedReentryOld &&
                  removedReentryFresh && *removedReentryFresh &&
                  !nsr::avmTruthy((*removedReentryFresh)->get("playing")) &&
                  removedReentryBox && *removedReentryBox &&
                  std::holds_alternative<double>(removedReentryBoxFrame) &&
                  std::get<double>(removedReentryBoxFrame) == 1.,
              "A button-driven seek re-placed a child that an authored RemoveObject2 "
              "had taken off the container's display list, but the fresh child kept "
              "playing: the frame-1 Stop of the re-instantiated clip must run at the "
              "end of the button action sequence, while a child that merely appears "
              "in a seeked frame still runs no descendant entry");
        s.open(dir + "/avm1-button-seek-move-replacement-entry-demo.swf");
        s.resolution = {650, 550};
        s.resume();
        // Do NOT pre-advance: the seek must cross the intermediate removal without
        // NSR having visited it, which is the leo56 `b`/`fahrkarte` shape.
        const auto seekReplacementRootValue = s.avm1GlobalProperty("_root");
        const auto seekReplacementRoot = std::get_if<nsr::AvmObjectPtr>(
            &seekReplacementRootValue);
        const auto seekReplacementBoxValue = seekReplacementRoot && *seekReplacementRoot
                                                 ? (*seekReplacementRoot)->get("box")
                                                 : nsr::AvmValue(std::monostate{});
        const auto seekReplacementBox = std::get_if<nsr::AvmObjectPtr>(
            &seekReplacementBoxValue);
        s.enqueueInput({"mouse", 120, 120, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 120, 120, false});
        s.advance(0.);
        const auto seekReplacementFreshValue = seekReplacementBox && *seekReplacementBox
                                                   ? (*seekReplacementBox)->get("t")
                                                   : nsr::AvmValue(std::monostate{});
        const auto seekReplacementFresh = std::get_if<nsr::AvmObjectPtr>(
            &seekReplacementFreshValue);
        const auto seekReplacementChar = seekReplacementFresh && *seekReplacementFresh
                                             ? (*seekReplacementFresh)->get("characterId")
                                             : nsr::AvmValue(std::monostate{});
        const auto seekReplacementBoxFrame = seekReplacementBox && *seekReplacementBox
                                                 ? (*seekReplacementBox)->get("currentFrame")
                                                 : nsr::AvmValue(std::monostate{});
        check(seekReplacementFresh && *seekReplacementFresh &&
                  std::holds_alternative<double>(seekReplacementChar) &&
                  std::get<double>(seekReplacementChar) == 98. &&
                  !nsr::avmTruthy((*seekReplacementFresh)->get("playing")) &&
                  seekReplacementBox && *seekReplacementBox &&
                  std::holds_alternative<double>(seekReplacementBoxFrame) &&
                  std::get<double>(seekReplacementBoxFrame) == 4.,
              "A button seek crossed a frame that replaced a previously occupied depth "
              "with a different character, but NSR did not run the fresh clip's frame-1 "
              "Stop: the new instance must be stopped at the end of the button action "
              "sequence even though the refresh binds only the destination frame and "
              "never visits the intermediate RemoveObject2 (leo56's `b.fahrkarte`); a "
              "child whose depth first appears on the destination still runs no entry");
        s.open(dir + "/avm1-relative-parent-target-demo.swf");
        const auto parentTargetRootValue = s.avm1GlobalProperty("_root");
        const auto parentTargetRoot = std::get_if<nsr::AvmObjectPtr>(&parentTargetRootValue);
        const auto parentTargetValue = parentTargetRoot && *parentTargetRoot
                                           ? (*parentTargetRoot)->get("parent")
                                           : nsr::AvmValue(std::monostate{});
        const auto parentTarget = std::get_if<nsr::AvmObjectPtr>(&parentTargetValue);
        const auto parentTargetFrame = parentTarget && *parentTarget
                                           ? (*parentTarget)->get("currentFrame")
                                           : nsr::AvmValue(std::monostate{});
        check(s.playable && parentTarget && *parentTarget &&
                  std::get_if<double>(&parentTargetFrame) &&
                  std::get<double>(parentTargetFrame) == 2.,
              "AVM1 SetTarget ../ did not navigate the parent timeline label");
        // A root stopped by an authored Stop keeps progressing its clip clock.
        // When a child later resumes that root through ../ Play, the root must
        // adopt the elapsed clock instead of rewinding to its parked playhead;
        // otherwise every refresh whose frame is still behind the stopped
        // refresh's clock leaves the root frozen (MRS's 18-frame paper stall).
        s.open(dir + "/avm1-nested-button-parent-play-demo.swf");
        s.gotoLabel("Wait", false);
        const auto resumeRootValue = s.avm1GlobalProperty("_root");
        const auto resumeRoot = std::get_if<nsr::AvmObjectPtr>(&resumeRootValue);
        const double pinFrameSeconds = 1. / (s.movie->swf.fps * s.speed);
        s.enqueueInput({QStringLiteral("mousemove"), 110., 60., false, 0});
        s.advance(0.);
        s.advance(pinFrameSeconds);
        s.enqueueInput({QStringLiteral("mouse"), 110., 60., true, 0});
        s.advance(0.);
        s.enqueueInput({QStringLiteral("mouse"), 110., 60., false, 0});
        s.advance(0.);
        for (int frame = 0; frame < 16; ++frame)
            s.advance(pinFrameSeconds);
        const auto resumedFrameValue = resumeRoot && *resumeRoot
                                           ? (*resumeRoot)->get("currentFrame")
                                           : nsr::AvmValue(std::monostate{});
        const auto resumedFrame = std::get_if<double>(&resumedFrameValue);
        check(s.playable && resumedFrame && *resumedFrame >= 2.,
              "A child clip's ../ Play resumed a stopped root but the root kept its stale "
              "playhead clock, freezing the stage until the elapsed clip clock caught up");
        s.open(dir + "/avm1-sibling-target-before-refresh-demo.swf");
        const auto siblingTargetRootValue = s.avm1GlobalProperty("_root");
        const auto siblingTargetRoot = std::get_if<nsr::AvmObjectPtr>(
            &siblingTargetRootValue);
        const auto siblingTargetValue = siblingTargetRoot && *siblingTargetRoot
                                            ? (*siblingTargetRoot)->get("sibling")
                                            : nsr::AvmValue(std::monostate{});
        const auto siblingTarget = std::get_if<nsr::AvmObjectPtr>(&siblingTargetValue);
        s.advance(1. / (s.movie->swf.fps * s.speed));
        check(s.playable && siblingTarget && *siblingTarget &&
                  nsr::avmTruthy((*siblingTarget)->get("playing")),
              "AVM1 SetTarget ../sibling could not reach a sibling bound later in the same refresh");
        s.open(dir + "/avm1-frame-step-boundaries-demo.swf");
        const auto navigationRootValue = s.avm1GlobalProperty("_root");
        const auto navigationRoot = std::get_if<nsr::AvmObjectPtr>(&navigationRootValue);
        const auto nextFrameChildValue = navigationRoot && *navigationRoot
                                             ? (*navigationRoot)->get("skip")
                                             : nsr::AvmValue(std::monostate{});
        const auto prevFrameChildValue = navigationRoot && *navigationRoot
                                             ? (*navigationRoot)->get("prev")
                                             : nsr::AvmValue(std::monostate{});
        const auto nextFrameChild = std::get_if<nsr::AvmObjectPtr>(&nextFrameChildValue);
        const auto prevFrameChild = std::get_if<nsr::AvmObjectPtr>(&prevFrameChildValue);
        check(s.playable && nextFrameChild && *nextFrameChild &&
                  nsr::avmNumber((*nextFrameChild)->get("currentFrame")) == 2. &&
                  !nsr::avmTruthy((*nextFrameChild)->get("playing")),
              "AVM1 NextFrame did not stop the named child on its next frame");
        check(prevFrameChild && *prevFrameChild &&
                  nsr::avmNumber((*prevFrameChild)->get("currentFrame")) == 1. &&
                  nsr::avmTruthy((*prevFrameChild)->get("playing")),
              "AVM1 PrevFrame wrapped around at the first child frame");
        s.advance(2. / s.movie->swf.fps);
        check(nsr::avmNumber((*nextFrameChild)->get("currentFrame")) == 2. &&
                  !nsr::avmTruthy((*nextFrameChild)->get("playing")),
              "AVM1 NextFrame resumed the child at its last frame");
        s.open(dir + "/avm1-child-goto-frame-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto gotoFrameRootValue = s.avm1GlobalProperty("_root");
        const auto gotoFrameRoot = std::get_if<nsr::AvmObjectPtr>(&gotoFrameRootValue);
        const auto gotoFrameChild = gotoFrameRoot && *gotoFrameRoot
                                        ? (*gotoFrameRoot)->childAt(0)
                                        : nsr::AvmObjectPtr{};
        const auto gotoFrameCurrent = gotoFrameChild
                                          ? gotoFrameChild->get("currentFrame")
                                          : nsr::AvmValue(std::monostate{});
        const auto gotoFrameDescription =
            "AVM1 child GotoFrame did not select frame 2 and stop playback (frame=" +
            std::to_string(nsr::avmNumber(gotoFrameCurrent)) + ", playing=" +
            std::to_string(nsr::avmTruthy(gotoFrameChild ? gotoFrameChild->get("playing")
                                                         : nsr::AvmValue(false))) + ")";
        check(s.playable && gotoFrameChild &&
                  nsr::avmNumber(gotoFrameCurrent) == 2. &&
                  !nsr::avmTruthy(gotoFrameChild->get("playing")),
              gotoFrameDescription.c_str());
        // ActionSetTarget then ActionGotoFrame must move the named child's playhead, not the
        // root's: the root stays on its authored load frame while the placed child takes the
        // zero-based seek, which is the load-time ordering a container uses before its first tick.
        s.open(dir + "/avm1-set-target-child-goto-frame-demo.swf");
        const auto seekRootValue = s.avm1GlobalProperty("_root");
        const auto seekRoot = std::get_if<nsr::AvmObjectPtr>(&seekRootValue);
        const auto seekChildValue = seekRoot && *seekRoot
                                        ? (*seekRoot)->get("seek")
                                        : nsr::AvmValue(std::monostate{});
        const auto seekChild = std::get_if<nsr::AvmObjectPtr>(&seekChildValue);
        const auto seekRootFrame = seekRoot && *seekRoot
                                       ? (*seekRoot)->get("currentFrame")
                                       : nsr::AvmValue(std::monostate{});
        const auto seekChildFrame = seekChild && *seekChild
                                        ? (*seekChild)->get("currentFrame")
                                        : nsr::AvmValue(std::monostate{});
        check(s.playable && seekChild && *seekChild &&
                  nsr::avmNumber(seekChildFrame) == 3. &&
                  std::get_if<double>(&seekRootFrame) &&
                  std::get<double>(seekRootFrame) == 1.,
              "AVM1 SetTarget plus GotoFrame moved the root instead of the named child");
        // Authored order inside the frame must not change what runs: the same action list
        // written before the placement still executes at that frame's ShowFrame tag, after
        // the placement exists, so the named child keeps the same seek result.
        s.open(dir + "/avm1-set-target-place-order-demo.swf");
        const auto orderSeekRootValue = s.avm1GlobalProperty("_root");
        const auto orderSeekRoot = std::get_if<nsr::AvmObjectPtr>(&orderSeekRootValue);
        const auto orderSeekChildValue = orderSeekRoot && *orderSeekRoot
                                             ? (*orderSeekRoot)->get("seek")
                                             : nsr::AvmValue(std::monostate{});
        const auto orderSeekChild = std::get_if<nsr::AvmObjectPtr>(&orderSeekChildValue);
        const auto orderSeekChildFrame = orderSeekChild && *orderSeekChild
                                             ? (*orderSeekChild)->get("currentFrame")
                                             : nsr::AvmValue(std::monostate{});
        const auto orderSeekRootFrame = orderSeekRoot && *orderSeekRoot
                                            ? (*orderSeekRoot)->get("currentFrame")
                                            : nsr::AvmValue(std::monostate{});
        check(s.playable && orderSeekChild && *orderSeekChild &&
                  nsr::avmNumber(orderSeekChildFrame) == 3. &&
                  std::get_if<double>(&orderSeekRootFrame) &&
                  std::get<double>(orderSeekRootFrame) == 1.,
              "AVM1 actions authored before the placement in the same frame lost the SetTarget seek");
        // Setting MovieClip._name changes the display-list name used by a later
        // SetTarget in the same DoAction; the renamed sprite's frame-2 Stop must
        // run while the stage root remains on its only authored frame.
        s.open(dir + "/avm1-setproperty-rename-target-demo.swf");
        const auto renameTargetRootValue = s.avm1GlobalProperty("_root");
        const auto renameTargetRoot = std::get_if<nsr::AvmObjectPtr>(&renameTargetRootValue);
        const auto renameTargetChild = renameTargetRoot && *renameTargetRoot
                                           ? (*renameTargetRoot)->childAt(0)
                                           : nsr::AvmObjectPtr{};
        check(s.playable && renameTargetRoot && *renameTargetRoot && renameTargetChild &&
                  nsr::avmString(renameTargetChild->get("name")) == "renamed" &&
                  nsr::avmNumber(renameTargetChild->get("currentFrame")) == 2. &&
                  !nsr::avmTruthy(renameTargetChild->get("playing")) &&
                  nsr::avmNumber((*renameTargetRoot)->get("currentFrame")) == 1.,
              "AVM1 SetProperty _name did not update later SetTarget path resolution");
        // A seek authored by an ANCESTOR moves a stopped child's playhead mid-frame: the
        // bind pass already computed that child's local tick at the PRE-seek frame, so a
        // descent that reuses it re-enters the pre-seek frame and replays its entry actions
        // — a frame-1 Stop re-stops the seeked clip and freezes every remove behind it
        // (leo56's container seeks its `a`/`bl`/`bl.t` clips; the frozen playheads kept the
        // holo subtree placed at tick 470). The destination frame's entry is queued for the
        // child's next advance, so the child keeps advancing after the seek.
        s.open(dir + "/avm1-ancestor-seek-stop-reentry-demo.swf");
        s.advance(3. / s.movie->swf.fps);
        const auto reentryRootValue = s.avm1GlobalProperty("_root");
        const auto reentryRoot = std::get_if<nsr::AvmObjectPtr>(&reentryRootValue);
        const auto reentryChildValue = reentryRoot && *reentryRoot
                                          ? (*reentryRoot)->get("seek")
                                          : nsr::AvmValue(std::monostate{});
        const auto reentryChild = std::get_if<nsr::AvmObjectPtr>(&reentryChildValue);
        const auto reentryChildFrame = reentryChild && *reentryChild
                                          ? (*reentryChild)->get("currentFrame")
                                          : nsr::AvmValue(std::monostate{});
        check(s.playable && reentryChild && *reentryChild &&
                  nsr::avmNumber(reentryChildFrame) == 4. &&
                  nsr::avmTruthy((*reentryChild)->get("playing")),
              "AVM1 ancestor seek re-entered the stopped child's pre-seek frame and replayed its Stop");
        // A placement authored beyond frame 1 must not run its clip's frame-1 ENTRY in an
        // earlier tick: the bind pass attaches every authored placement at load, and a
        // frame-1 Stop in that clip then ran at startup in ROOT context — pausing the
        // session and freezing the root one tick behind (leo56's container places `a` at
        // its frame 50; the reference's tick-470 stream never ran that Stop at startup
        // while ours did, behind the extra Stop and the frozen `@1` removes). The entry
        // waits for the placement's own playhead: the placing tick lands the child at
        // frame 1 and runs its entry AFTER the placement exists, and the ancestor's
        // seek in the NEXT frame moves the stopped clip on.
        s.open(dir + "/avm1-placed-child-entry-defer-demo.swf");
        s.advance(2. / s.movie->swf.fps);
        const auto entryDeferRootValue = s.avm1GlobalProperty("_root");
        const auto entryDeferRoot = std::get_if<nsr::AvmObjectPtr>(&entryDeferRootValue);
        const auto entryDeferChildValue = entryDeferRoot && *entryDeferRoot
                                             ? (*entryDeferRoot)->get("seek")
                                             : nsr::AvmValue(std::monostate{});
        const auto entryDeferChild = std::get_if<nsr::AvmObjectPtr>(&entryDeferChildValue);
        const auto entryDeferChildFrame = entryDeferChild && *entryDeferChild
                                             ? (*entryDeferChild)->get("currentFrame")
                                             : nsr::AvmValue(std::monostate{});
        const auto entryDeferRootFrame = entryDeferRoot && *entryDeferRoot
                                            ? (*entryDeferRoot)->get("currentFrame")
                                            : nsr::AvmValue(std::monostate{});
        check(s.playable && entryDeferChild && *entryDeferChild &&
                  nsr::avmNumber(entryDeferChildFrame) == 1. &&
                  !nsr::avmTruthy((*entryDeferChild)->get("playing")) &&
                  std::get_if<double>(&entryDeferRootFrame) &&
                  std::get<double>(entryDeferRootFrame) == 5. &&
                  nsr::avmTruthy((*entryDeferRoot)->get("playing")),
              "A placement authored beyond frame 1 ran its clip's frame-1 entry before the placing tick");
        // An ancestor's seek that re-enters a clip's frame 1 must not run that entry inline at
        // the GotoFrame: the reference runs the destination frame's entry in the regular descent,
        // AFTER the seeking DoAction's remaining actions (leo56's container frame 66 seeks its
        // stopped `a` back to frame 1 and the same DoAction then seeks `bl`; ruffle-d42 lines
        // 597-604 run `a`'s Stop only after the `bl` Play). The cf8 fixture makes the order
        // observable: `a`'s frame-1 entry seeks its own child `c` to frame 3 and the DoAction
        // tail seeks `a/c` to frame 5 -- whichever seek runs last wins, so the re-entry tick
        // reads c=3 (deferred) against the old inline 5. The destination frame's PLACEMENTS
        // still install in the goto pass (the rope-room one-frame hunger flash stays covered);
        // only the entry script defers, and only a true self-goto enters inline.
        s.speed = 1.;
        s.open(dir + "/avm1-reentry-order-after-seek-demo.swf");
        // The root's authored Stop (ActionStop 0x07 at root frame 2) freezes the root playhead
        // while placed clips keep advancing; stepping one tick per call mirrors the worker path.
        s.advance(1. / s.movie->swf.fps);
        s.advance(1. / s.movie->swf.fps);
        const auto orderRootValue = s.avm1GlobalProperty("_root");
        const auto orderRoot = std::get_if<nsr::AvmObjectPtr>(&orderRootValue);
        const auto orderBoxValue = orderRoot && *orderRoot
                                     ? (*orderRoot)->get("box")
                                     : nsr::AvmValue(std::monostate{});
        const auto orderBox = std::get_if<nsr::AvmObjectPtr>(&orderBoxValue);
        const auto orderAValue = orderBox && *orderBox
                                   ? (*orderBox)->get("a")
                                   : nsr::AvmValue(std::monostate{});
        const auto orderA = std::get_if<nsr::AvmObjectPtr>(&orderAValue);
        const auto orderCValue = orderA && *orderA
                                   ? (*orderA)->get("c")
                                   : nsr::AvmValue(std::monostate{});
        const auto orderC = std::get_if<nsr::AvmObjectPtr>(&orderCValue);
        const auto orderCFrame = orderC && *orderC
                                   ? (*orderC)->get("currentFrame")
                                   : nsr::AvmValue(std::monostate{});
        const auto orderAFrame = orderA && *orderA
                                   ? (*orderA)->get("currentFrame")
                                   : nsr::AvmValue(std::monostate{});
        const auto orderAPlaying = orderA && *orderA
                                      ? (*orderA)->get("playing")
                                      : nsr::AvmValue(std::monostate{});
        const auto orderRootWidth = orderRoot && *orderRoot
                                      ? (*orderRoot)->get("width")
                                      : nsr::AvmValue(std::monostate{});
        const auto orderRootHeight = orderRoot && *orderRoot
                                      ? (*orderRoot)->get("height")
                                      : nsr::AvmValue(std::monostate{});
        check(s.playable && orderBox && *orderBox && orderA && *orderA && orderC && *orderC &&
                  nsr::avmNumber(orderAFrame) == 1. &&
                  nsr::avmTruthy(orderAPlaying) &&
                  std::get_if<double>(&orderCFrame) &&
                  std::get<double>(orderCFrame) == 3. &&
                  nsr::avmNumber(orderRootWidth) == 0. &&
                  nsr::avmNumber(orderRootHeight) == 0.,
              "An ancestor seek re-entering frame 1 ran the destination entry inline before the DoAction tail, or the root answered its RECT instead of the content-bounds pair (this display draws nothing, so the pair answers 0)");
        // The seek-back re-entry rung (cf9): `m` stops at its frame 4 (its entry opens with the
        // Stop, and the reference's Stop ends that DoAction's record sequence -- the entry's
        // trailing SetTarget/GotoFrame/Play never run, so the shared `c` keeps the frame-2 answer
        // from `m`'s frame-1 entry), the container seeks `m` back to frame 1 at its frame 5, and
        // the playhead walks back to 4 -- the reference re-runs `m`'s frame-1 entry and Stop a
        // THIRD time (leo56's `bl` answers a third frame-44 Stop at the ruffle-d52 step-1 tail),
        // so `m` must sit stopped at 4 with `c` at 2 at tick 9; a suppressed re-entry would leave
        // `m` playing past 4.
        s.open(dir + "/avm1-seek-back-reentry-demo.swf");
        for (int tick = 0; tick < 9; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto backRootValue = s.avm1GlobalProperty("_root");
        const auto backRoot = std::get_if<nsr::AvmObjectPtr>(&backRootValue);
        const auto backKValue = backRoot && *backRoot
                                  ? (*backRoot)->get("k")
                                  : nsr::AvmValue(std::monostate{});
        const auto backK = std::get_if<nsr::AvmObjectPtr>(&backKValue);
        const auto backMValue = backK && *backK
                                  ? (*backK)->get("m")
                                  : nsr::AvmValue(std::monostate{});
        const auto backM = std::get_if<nsr::AvmObjectPtr>(&backMValue);
        const auto backCValue = backRoot && *backRoot
                                  ? (*backRoot)->get("c")
                                  : nsr::AvmValue(std::monostate{});
        const auto backC = std::get_if<nsr::AvmObjectPtr>(&backCValue);
        const auto backMFrame = backM && *backM
                                  ? (*backM)->get("currentFrame")
                                  : nsr::AvmValue(std::monostate{});
        const auto backMPlaying = backM && *backM
                                    ? (*backM)->get("playing")
                                    : nsr::AvmValue(std::monostate{});
        const auto backCFrame = backC && *backC
                                  ? (*backC)->get("currentFrame")
                                  : nsr::AvmValue(std::monostate{});
        check(s.playable && backK && *backK && backM && *backM && backC && *backC &&
                  nsr::avmNumber(backMFrame) == 4. &&
                  !nsr::avmTruthy(backMPlaying),
              "The seeked clip's second arrival at its Stop frame skipped the frame entry, leaving m playing past 4");
        // The seeked-fresh-grandchild entry rung (cf10, leo56 step-1 opcode-34 family): the
        // container places `m` and, in the SAME frame's DoAction, seeks `m` to frame 2 and
        // `m/c` to frame 3 -- the placement's frame-1 entry loses to the seek, the
        // destination frame's PLACEMENTS still install (so `c` exists), and the
        // destination frame's ENTRY runs in the same pass: `c`'s frame-3 entry opens with
        // the Stop, so `c` must sit stopped at 3 (duel-cf10c: MATCH at every step; the
        // reference's 52nd leo56 step-1 opcode is exactly this `bl.t` frame-3 Stop).
        s.open(dir + "/avm1-seek-fresh-grandchild-entry-demo.swf");
        for (int tick = 0; tick < 5; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto freshRootValue = s.avm1GlobalProperty("_root");
        const auto freshRoot = std::get_if<nsr::AvmObjectPtr>(&freshRootValue);
        const auto freshKValue = freshRoot && *freshRoot
                                    ? (*freshRoot)->get("k")
                                    : nsr::AvmValue(std::monostate{});
        const auto freshK = std::get_if<nsr::AvmObjectPtr>(&freshKValue);
        const auto freshMValue = freshK && *freshK
                                    ? (*freshK)->get("m")
                                    : nsr::AvmValue(std::monostate{});
        const auto freshM = std::get_if<nsr::AvmObjectPtr>(&freshMValue);
        const auto freshCValue = freshM && *freshM
                                    ? (*freshM)->get("c")
                                    : nsr::AvmValue(std::monostate{});
        const auto freshC = std::get_if<nsr::AvmObjectPtr>(&freshCValue);
        const auto freshCFrame = freshC && *freshC
                                    ? (*freshC)->get("currentFrame")
                                    : nsr::AvmValue(std::monostate{});
        const auto freshCPlaying = freshC && *freshC
                                    ? (*freshC)->get("playing")
                                    : nsr::AvmValue(std::monostate{});
        check(s.playable && freshK && *freshK && freshM && *freshM && freshC && *freshC &&
                  nsr::avmNumber(freshCFrame) == 3. &&
                  !nsr::avmTruthy(freshCPlaying),
              "The same-frame seek of a freshly placed grandchild skipped the destination frame's entry, leaving c playing past its frame-3 Stop");
        // The seeked-placement entry variant (cf13, leo56 step-1 opcode 34 as landed by d67):
        // the container seeks `m` to frame 2 and BACK to frame 1, so `m`'s frame-1 placement
        // pass re-places `c` INSIDE the running action sequence. The reference treats that
        // re-placement as a fresh instantiation whose frame-1 entry is pending and runs it at
        // the END of the seeking sequence -- `c`'s frame-1 Stop lands after the DoAction's
        // own `m/c` seek moved `c` to frame 2 with Play, so `c` sits stopped at 2 at tick 5
        // (ruffle-d55 lines 621-624: `bl.t`'s frame-1 Stop is the 52nd step-1 opcode with
        // the post-seek playhead). Only strict descendants of the seeked subtree queue, the
        // target root stays out, and an entry entered in the running sequence does not
        // re-queue; without the pending-entry rule `c` plays on to 3.
        s.open(dir + "/avm1-seek-fresh-placement-entry-lose-demo.swf");
        for (int tick = 0; tick < 5; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto loseRootValue = s.avm1GlobalProperty("_root");
        const auto loseRoot = std::get_if<nsr::AvmObjectPtr>(&loseRootValue);
        const auto loseKValue = loseRoot && *loseRoot
                                    ? (*loseRoot)->get("k")
                                    : nsr::AvmValue(std::monostate{});
        const auto loseK = std::get_if<nsr::AvmObjectPtr>(&loseKValue);
        const auto loseMValue = loseK && *loseK
                                    ? (*loseK)->get("m")
                                    : nsr::AvmValue(std::monostate{});
        const auto loseM = std::get_if<nsr::AvmObjectPtr>(&loseMValue);
        const auto loseCValue = loseM && *loseM
                                    ? (*loseM)->get("c")
                                    : nsr::AvmValue(std::monostate{});
        const auto loseC = std::get_if<nsr::AvmObjectPtr>(&loseCValue);
        const auto loseCFrame = loseC && *loseC
                                    ? (*loseC)->get("currentFrame")
                                    : nsr::AvmValue(std::monostate{});
        const auto loseCPlaying = loseC && *loseC
                                    ? (*loseC)->get("playing")
                                    : nsr::AvmValue(std::monostate{});
        check(s.playable && loseK && *loseK && loseM && *loseM && loseC && *loseC &&
                  nsr::avmNumber(loseCFrame) == 3. && nsr::avmTruthy(loseCPlaying),
              "The seeked clip's re-placement inside the running sequence did not leave c at the reference frame 3 with Play active");
        // End-of-movie semantics for PLACED clips stay open: freezing a placed clip at its
        // last frame regressed the entry-defer fixture's loop re-entry (reference behavior
        // loops placed clips; only the ROOT freezes past the end), so the removed-instance
        // lifetime keys sit on the playhead phase rung, not on a clip freeze.
        // The drain leg of the seeked-placement rung (cf16): the container's frame-1 DoAction
        // places `c` fresh and `c`'s frame-1 Stop runs AT the placement refresh (c stops at 1);
        // the frame-2 RemoveObject2 takes `c` off the display list; the frame-3 seek re-places
        // `c` at frame 2 and the seek's entry lands there, so `c` sits stopped at 2. The
        // reference runs a seeked placement's entry at the seek, not at the next refresh.
        s.open(dir + "/avm1-seek-replacement-after-remove-entry-demo.swf");
        const auto replRootValue = s.avm1GlobalProperty("_root");
        const auto replRoot = std::get_if<nsr::AvmObjectPtr>(&replRootValue);
        const auto replKValue = replRoot && *replRoot
                                    ? (*replRoot)->get("k")
                                    : nsr::AvmValue(std::monostate{});
        const auto replK = std::get_if<nsr::AvmObjectPtr>(&replKValue);
        const auto replCValue = replK && *replK
                                    ? (*replK)->get("c")
                                    : nsr::AvmValue(std::monostate{});
        const auto replC = std::get_if<nsr::AvmObjectPtr>(&replCValue);
        const auto replCFrame = replC && *replC
                                    ? (*replC)->get("currentFrame")
                                    : nsr::AvmValue(std::monostate{});
        const auto replCPlaying = replC && *replC
                                      ? (*replC)->get("playing")
                                      : nsr::AvmValue(std::monostate{});
        check(s.playable && replK && *replK && replC && *replC &&
                  nsr::avmNumber(replCFrame) == 1. && !nsr::avmTruthy(replCPlaying),
              "A fresh placement outside any sequence left its frame-1 entry unrun at the placement refresh");
        s.speed = 1.;
        for (int tick = 0; tick < 2; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto replKValue3 = replRoot && *replRoot
                                     ? (*replRoot)->get("k")
                                     : nsr::AvmValue(std::monostate{});
        const auto replK3 = std::get_if<nsr::AvmObjectPtr>(&replKValue3);
        const auto replCValue3 = replK3 && *replK3
                                     ? (*replK3)->get("c")
                                     : nsr::AvmValue(std::monostate{});
        const auto replC3 = std::get_if<nsr::AvmObjectPtr>(&replCValue3);
        const auto replC3Frame = replC3 && *replC3
                                     ? (*replC3)->get("currentFrame")
                                     : nsr::AvmValue(std::monostate{});
        const auto replC3Playing = replC3 && *replC3
                                       ? (*replC3)->get("playing")
                                       : nsr::AvmValue(std::monostate{});
        check(s.playable && replC3 && *replC3 &&
                  nsr::avmNumber(replC3Frame) == 2. && !nsr::avmTruthy(replC3Playing),
              "The seek re-placement of the removed grandchild left its seeked entry unrun at the seek");
        {
            const auto pin = QJsonDocument::fromJson(bytes(
                dir + "/avm1-root-goto-skips-remove-replacement-entry-demo.assertions.json")).object();
            QStringList traceMessages;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Info);
            logger.setSink([&traceMessages](const nsr::LogRecord &record) {
                if (record.scope == "avm1.trace")
                    traceMessages << QString::fromStdString(record.message);
            });
            nsr::AvmSession skippedRemoveSession;
            skippedRemoveSession.open(
                dir + "/avm1-root-goto-skips-remove-replacement-entry-demo.swf");
            skippedRemoveSession.resume();
            skippedRemoveSession.advanceFrames(2);
            logger.setSink({});
            logger.setMinimum(nsr::LogLevel::Debug);
            const auto expectedTrace = pin.value("avm1_trace").toString().split('\n');
            const auto rootValue = skippedRemoveSession.avm1GlobalProperty("_root");
            const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
            check(skippedRemoveSession.playable &&
                      traceMessages == expectedTrace && root && *root &&
                      nsr::avmNumber((*root)->get("currentFrame")) == 4.,
                  qPrintable(QString("A root GotoFrame that skipped RemoveObject2 did not run the replacement's frame-1 entry: %1")
                                 .arg(traceMessages.join(QStringLiteral(" | ")))));
        }
        const auto rootActionOrderSpeed = s.speed;
        s.speed = 1.;
        s.open(dir + "/avm1-root-action-before-placement-demo.swf");
        s.advance(2. / s.movie->swf.fps);
        const auto rootActionOrderValue = s.avm1GlobalProperty("_root");
        const auto rootActionOrder = std::get_if<nsr::AvmObjectPtr>(&rootActionOrderValue);
        check(s.playable && rootActionOrder && *rootActionOrder &&
                  nsr::avmNumber((*rootActionOrder)->get("x")) == 12.,
              "A root DoAction authored before PlaceObject ran after the placed clip's first-frame entry");
        s.open(dir + "/avm1-placement-before-root-action-demo.swf");
        s.advance(2. / s.movie->swf.fps);
        const auto placementActionOrderValue = s.avm1GlobalProperty("_root");
        const auto placementActionOrder =
            std::get_if<nsr::AvmObjectPtr>(&placementActionOrderValue);
        check(s.playable && placementActionOrder && *placementActionOrder &&
                  nsr::avmNumber((*placementActionOrder)->get("x")) == 21.,
              "A placed clip's frame-1 entry authored before a root DoAction ran after the root action");
        s.open(dir + "/avm1-root-fresh-nested-entry-order-demo.swf");
        s.advance(2. / s.movie->swf.fps);
        const auto freshNestedOrderValue = s.avm1GlobalProperty("_root");
        const auto freshNestedOrderRoot =
            std::get_if<nsr::AvmObjectPtr>(&freshNestedOrderValue);
        check(s.playable && freshNestedOrderRoot && *freshNestedOrderRoot &&
                  nsr::avmNumber((*freshNestedOrderRoot)->get("order")) == 12.,
              "A new nested clip's frame-1 entry ran after an older sibling's frame entry");
        s.open(dir + "/avm1-nested-player-sibling-pass-order-demo.swf");
        s.advance(1. / s.movie->swf.fps);
        const auto nestedPlayerOrderValue = s.avm1GlobalProperty("_root");
        const auto nestedPlayerOrderRoot =
            std::get_if<nsr::AvmObjectPtr>(&nestedPlayerOrderValue);
        check(s.playable && nestedPlayerOrderRoot && *nestedPlayerOrderRoot &&
                  nsr::avmNumber((*nestedPlayerOrderRoot)->get("order")) == 132.,
              "The late nested frame entry did not preserve Ruffle's order around the parent action and sibling");
        s.open(dir + "/avm1-first-div-entry-order-demo.swf");
        s.advance(1. / s.movie->swf.fps);
        const auto firstDivOrderValue = s.avm1GlobalProperty("_root");
        const auto firstDivOrderRoot =
            std::get_if<nsr::AvmObjectPtr>(&firstDivOrderValue);
        check(s.playable && firstDivOrderRoot && *firstDivOrderRoot &&
                  nsr::avmNumber((*firstDivOrderRoot)->get("order")) == 412356.,
              "A nested goto did not preserve placement-path order around its destination");
        s.open(dir + "/avm1-goto-preassigned-nested-sibling-order-demo.swf");
        s.advance(8. / s.movie->swf.fps);
        s.advance(1. / s.movie->swf.fps);
        const auto gotoPreassignedNestedOrderValue = s.avm1GlobalProperty("_root");
        const auto gotoPreassignedNestedOrderRoot =
            std::get_if<nsr::AvmObjectPtr>(&gotoPreassignedNestedOrderValue);
        check(s.playable && gotoPreassignedNestedOrderRoot &&
                  *gotoPreassignedNestedOrderRoot &&
                  nsr::avmNumber((*gotoPreassignedNestedOrderRoot)->get("order")) == 12.,
              "A nested child kept its pre-bind sequence instead of joining after its direct sibling's Goto bind");
        s.speed = rootActionOrderSpeed;
        // The next-frame seek variant of the seeked-placement entry rung (cf23): the container's
        // frame-3 seek re-enters `m`'s placing frame and the placement pass re-places the REMOVED
        // `c` fresh INSIDE the sequence, but the seek of `c` is authored on the container's NEXT
        // frame, outside that sequence. The reference drains the fresh placement's frame-1 entry
        // at the SEEKING sequence's end; the next frame's `SetTarget m/c` + `GotoFrame` (no Play)
        // moves the stopped instance to frame 2 and leaves it stopped. Both engines expose that
        // AVM value.
        s.open(dir + "/avm1-seek-fresh-placement-next-frame-entry-lose-demo.swf");
        for (int tick = 0; tick < 3; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto lose23RootValue = s.avm1GlobalProperty("_root");
        const auto lose23Root = std::get_if<nsr::AvmObjectPtr>(&lose23RootValue);
        const auto lose23MValue = lose23Root && *lose23Root
                                      ? (*lose23Root)->get("m")
                                      : nsr::AvmValue(std::monostate{});
        const auto lose23M = std::get_if<nsr::AvmObjectPtr>(&lose23MValue);
        const auto lose23CValue = lose23M && *lose23M
                                      ? (*lose23M)->get("c")
                                      : nsr::AvmValue(std::monostate{});
        const auto lose23C = std::get_if<nsr::AvmObjectPtr>(&lose23CValue);
        const auto lose23CFrame = lose23C && *lose23C
                                      ? (*lose23C)->get("currentFrame")
                                      : nsr::AvmValue(std::monostate{});
        const auto lose23CPlaying = lose23C && *lose23C
                                        ? (*lose23C)->get("playing")
                                        : nsr::AvmValue(std::monostate{});
        check(s.playable && lose23M && *lose23M && lose23C && *lose23C &&
                  nsr::avmNumber(lose23CFrame) == 2. && !nsr::avmTruthy(lose23CPlaying),
              "The next-frame seek of a fresh seek-refresh re-placement did not move the stopped clip to frame 2");
        // The bare-Stop frame-action canon (cf18, the leo56 container-234 phase shape): a clip's
        // own frame action that opens with Stop (0x07) freezes the CLIP at that frame -- the
        // reference's step-1 stream shows `Stop base=_level0.instance3 target_frame=Some(111)`
        // and 234 never advanced past 111 -- while the root keeps advancing and looping. A
        // trailing Play in the same stream resumes the clip (tested: both engines agree), so the
        // freeze pins the bare Stop. The root's own Stop still freezes the root (the Game pause).
        s.open(dir + "/avm1-stop-ends-frame-action-demo.swf");
        for (int tick = 0; tick < 2; ++tick)
            s.advance(0.034);
        const auto stopRootValue = s.avm1GlobalProperty("_root");
        const auto stopRoot = std::get_if<nsr::AvmObjectPtr>(&stopRootValue);
        const auto stopKValue = stopRoot && *stopRoot
                                    ? (*stopRoot)->get("k")
                                    : nsr::AvmValue(std::monostate{});
        const auto stopK = std::get_if<nsr::AvmObjectPtr>(&stopKValue);
        const auto stopKFrame = stopK && *stopK
                                    ? (*stopK)->get("currentFrame")
                                    : nsr::AvmValue(std::monostate{});
        const auto stopKPlaying = stopK && *stopK
                                      ? (*stopK)->get("playing")
                                      : nsr::AvmValue(std::monostate{});
        check(s.playable && stopK && *stopK &&
                  nsr::avmNumber(stopKFrame) == 3. && !nsr::avmTruthy(stopKPlaying),
              "A bare Stop in a clip's frame action left the clip advancing instead of frozen at that frame");
        for (int tick = 0; tick < 2; ++tick)
            s.advance(0.034);
        const auto stopKFrame2 = stopK && *stopK
                                     ? (*stopK)->get("currentFrame")
                                     : nsr::AvmValue(std::monostate{});
        const auto stopKPlaying2 = stopK && *stopK
                                       ? (*stopK)->get("playing")
                                       : nsr::AvmValue(std::monostate{});
        check(s.playable && stopK && *stopK &&
                  nsr::avmNumber(stopKFrame2) == 3. && !nsr::avmTruthy(stopKPlaying2),
              "The root's loop re-bound unfroze the stopped clip (the freeze survives the loop while the root keeps advancing)");
        // The fresh-instantiation subtree canon (cf19): a clip instantiated MID-movie enters
        // at frame 1 -- `post_instantiation` adds the clip's FRAME-1 children during its
        // instantiation, so the frame-1 sprite takes the next `instanceN` and joins the list
        // BEFORE the late sprite placed deeper in the container's timeline. leo56's depth-71
        // numbering shift reads off this rule: the reference numbered the container's frame-1
        // button 61 `instance4` at the instantiation, while a walk landing on the parent's
        // tick numbered the frame-142 button 195 first and pushed 61 to `instance16`.
        s.open(dir + "/avm1-fresh-instantiation-subtree-numbering-demo.swf");
        // Step two individual Player frames to land on the container's frame-1 entry
        // (root frame 3, container frame 1) where the
        // frame-1 sprite is on the playhead and the late sprite is not yet numbered.
        s.speed = 1.;
        for (int tick = 0; tick < 2; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto freshNamingState = s.debugScalarState();
        check(freshNamingState.value(QStringLiteral("avm1.clip._root.instance1#1.characterId")).toDouble() == 92. &&
                  freshNamingState.value(QStringLiteral("avm1.clip._root.instance1#1.currentFrame")).toDouble() == 1. &&
                  freshNamingState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.characterId")).toDouble() == 93.,
              "A mid-movie instantiation fast-forwarded the container past its frame-1 entry");
        s.speed = 1.;
        for (int tick = 0; tick < 3; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto freshLateState = s.debugScalarState();
        check(freshLateState.value(QStringLiteral("avm1.clip._root.instance1#1.instance3#2.characterId")).toDouble() == 94. &&
                  freshLateState.value(QStringLiteral("avm1.clip._root.instance1#1.currentFrame")).toDouble() == 4.,
              ("The late sprite took the frame-1 sprite's number instead of the next one in add order: late=" +
               std::to_string(freshLateState.value(QStringLiteral(
                   "avm1.clip._root.instance1#1.instance3#2.characterId")).toDouble(-1.)) +
               " frame=" + std::to_string(freshLateState.value(QStringLiteral(
                   "avm1.clip._root.instance1#1.currentFrame")).toDouble(-1.))).c_str());
        s.speed = rootActionOrderSpeed;
        // The clip bounds pair unions in integer Twips (cf20): a 40 px box placed with a=d=
        // 57044/65536 maps to 696.3379 twips, and the reference's node-bounds grid answers
        // 34.8 px, not the float accumulation's 34.81689453125 (leo56's `a.width` 57.92687606811524
        // against its 57.95; `_root.height` 789.05 against 789.1 is the same grid one level up).
        s.open(dir + "/avm1-bounds-union-twip-quantization-demo.swf");
        for (int tick = 0; tick < 1; ++tick)
            s.advance(0.034);
        const auto quantizedState = s.debugScalarState();
        check(quantizedState.value(QStringLiteral("avm1.clip._root.instance1#1.width")).toDouble() == 34.8 &&
                  quantizedState.value(QStringLiteral("avm1.clip._root.instance1#1.height")).toDouble() == 34.8,
              "The clip bounds pair kept the float accumulation instead of the twip grid");
        // A static DefineText answers its authored TextBounds RECT as the engine bounds
        // pair (the reference's text self-bounds are tag.bounds; leo56's text 34 at an
        // identity placement answers 41.2/31.9 px for its 824/638-twip RECT).
        s.open(dir + "/avm1-define-text-bounds-demo.swf");
        for (int tick = 0; tick < 1; ++tick)
            s.advance(0.034);
        const auto textBoundsState = s.debugScalarState();
        check(textBoundsState.value(QStringLiteral("avm1.clip._root.@1.width")).toDouble() == 41.2 &&
                  textBoundsState.value(QStringLiteral("avm1.clip._root.@1.height")).toDouble() == 31.9,
              "A static DefineText instance answered no bounds pair instead of its authored RECT");
        // The bounds chain truncates each Fixed x Twips product to the integer-Twips grid
        // like the reference's `mul_int` (cf26): the 800-twip square at scale 57044/65536 under
        // tx 260 maps its far corner to (57044*800)>>16 + 260 = 956 twips, so the pair answers
        // 696 twips = 34.8 px, not the 34.815625 px a full-precision shift keeps (leo56's
        // `_root.height` 15782 twips against the fractional chain's 15781.26).
        s.open(dir + "/avm1-bounds-chain-twip-truncation-demo.swf");
        for (int tick = 0; tick < 1; ++tick)
            s.advance(0.034);
        const auto chainTruncState = s.debugScalarState();
        check(chainTruncState.value(QStringLiteral("avm1.clip._root.width")).toDouble() == 34.8 &&
                  chainTruncState.value(QStringLiteral("avm1.clip._root.height")).toDouble() == 34.8 &&
                  chainTruncState.value(QStringLiteral("avm1.clip._root.instance1#1.width")).toDouble() == 40. &&
                  chainTruncState.value(QStringLiteral("avm1.clip._root.instance1#1.height")).toDouble() == 40.,
              "The bounds chain kept the sub-twip product remainder instead of the Twips grid");
        // cf27: the debug surface walks the LIVE child display list. The container stops on
        // frame 1, its child sprite advances to frame 2 where a Move restores full scale;
        // the container must answer 40 px, not the stale authored frame-1 half-scale 20 px.
        s.open(dir + "/avm1-live-child-bounds-demo.swf");
        for (int tick = 0; tick < 1; ++tick)
            s.advance(0.034);
        const auto liveBoundsState = s.debugScalarState();
        check(liveBoundsState.value(QStringLiteral("avm1.clip._root.s#1.currentFrame")).toDouble() == 1. &&
                  liveBoundsState.value(QStringLiteral("avm1.clip._root.s#1.c#1.currentFrame")).toDouble() == 2. &&
                  liveBoundsState.value(QStringLiteral("avm1.clip._root.s#1.width")).toDouble() == 40. &&
                  liveBoundsState.value(QStringLiteral("avm1.clip._root.s#1.height")).toDouble() == 40.,
              "A stopped container reported its stale authored bounds instead of its live child bounds");
        // cf37: a button's engine bounds fold the children of its CURRENT visual state.
        // The fixture has no Up record; its Over|Down record scales a 40 px shape to 80 px
        // and its Hit record carries a separate 40 px shape. The reference answers 0 at idle,
        // 80 while the pointer is over the button, and 0 again after leaving. The worker's
        // `advance(0.)` immediate-input path must refresh the cached debug pair on the same
        // input, not one movie frame later.
        s.open(dir + "/avm1-button-live-child-bounds-demo.swf");
        s.advance(0.034);
        s.enqueueInput({"mousemove", 20., 20., false, 0});
        s.advance(0.);
        const auto buttonOverState = s.debugScalarState();
        check(buttonOverState.value(QStringLiteral("avm1.clip._root.width")).toDouble() == 80. &&
                  buttonOverState.value(QStringLiteral("avm1.clip._root.m#1.width")).toDouble() == 80. &&
                  buttonOverState.value(QStringLiteral("avm1.clip._root.m#1.instance1#1.width")).toDouble() == 80. &&
                  buttonOverState.value(QStringLiteral("avm1.clip._root.m#1.instance1#1.height")).toDouble() == 80.,
              "A hovered button's current-state child bounds were absent from the same-frame debug state");
        s.enqueueInput({"mousemove", 500., 500., false, 0});
        s.advance(0.);
        const auto buttonIdleState = s.debugScalarState();
        check(buttonIdleState.value(QStringLiteral("avm1.clip._root.width")).toDouble() == 0. &&
                  buttonIdleState.value(QStringLiteral("avm1.clip._root.m#1.width")).toDouble() == 0. &&
                  buttonIdleState.value(QStringLiteral("avm1.clip._root.m#1.instance1#1.width")).toDouble() == 0.,
              "A button kept its Over-state child bounds after the pointer left it");
        // One button action can seek a child and then the root in the same AVM1 sequence.
        // The reference queues both destination DoActions on its single action queue, in
        // call order, so the child's frame-2 script copies x before the root's frame-2
        // script writes x=2: the observable answer is x=2, y=0. Draining root entries
        // first answered y=2 and made leo56's exit click replay the front-room Leo
        // animation after the child's exit-frame stops instead of before them.
        s.open(dir + "/avm1-button-child-root-entry-order-demo.swf");
        s.advance(0.034);
        s.advance(0.034);
        s.enqueueInput({"mousemove", 10., 10., false, 0});
        s.enqueueInput({"mouse", 10., 10., true, 0});
        s.enqueueInput({"mouse", 10., 10., false, 0});
        s.advance(0.034);
        const auto childRootOrderValue = s.avm1GlobalProperty("_root");
        const auto childRootOrder = std::get_if<nsr::AvmObjectPtr>(&childRootOrderValue);
        const auto childRootOrderX = childRootOrder ? (*childRootOrder)->get("x")
                                                    : nsr::AvmValue(std::monostate{});
        const auto childRootOrderY = childRootOrder ? (*childRootOrder)->get("y")
                                                    : nsr::AvmValue(std::monostate{});
        const auto childRootOrderFrame = childRootOrder ? (*childRootOrder)->get("currentFrame")
                                                        : nsr::AvmValue(std::monostate{});
        check(s.playable && childRootOrder && std::get_if<double>(&childRootOrderX) &&
                  std::get<double>(childRootOrderX) == 2. && std::get_if<double>(&childRootOrderY) &&
                  std::get<double>(childRootOrderY) == 0. &&
                  nsr::avmNumber(childRootOrderFrame) == 2.,
              "A child frame entry and a root frame script from one button action ran out of goto order");
        // A button inside a sprite can seek its OWN containing timeline from an action list.
        // The reference queues that destination frame's DoAction until the action list ends,
        // so the button's later y=1 write is overwritten by the frame-2 entry's y=2.
        // Inline self-goto entry answered y=1 and ran leo56's room animation too early.
        s.open(dir + "/avm1-button-self-goto-entry-defer-demo.swf");
        s.advance(0.034);
        s.advance(0.034);
        s.enqueueInput({"mousemove", 10., 10., false, 0});
        s.enqueueInput({"mouse", 10., 10., true, 0});
        s.enqueueInput({"mouse", 10., 10., false, 0});
        s.advance(0.034);
        const auto selfGotoRootValue = s.avm1GlobalProperty("_root");
        const auto selfGotoRoot = std::get_if<nsr::AvmObjectPtr>(&selfGotoRootValue);
        const auto selfGotoY = selfGotoRoot ? (*selfGotoRoot)->get("y")
                                            : nsr::AvmValue(std::monostate{});
        check(s.playable && selfGotoRoot && std::get_if<double>(&selfGotoY) &&
                  std::get<double>(selfGotoY) == 2.,
              "A self-goto from a button action ran its destination DoAction before the action ended");
        // A root frame-script goto must leave the current script's final write and its
        // Play in place before the queued destination entries run. The root frame-2
        // entry then runs before the frame-1 entry of the child it newly places:
        // x=3 -> 32 -> 321 and y=2 -> 1. Running the child's Stop inline inside the
        // goto produced x=312/y=2 and showed leo56's generator-room puzzle at the hub.
        s.open(dir + "/avm1-frame-goto-child-entry-order-demo.swf");
        s.advance(0.034);
        const auto frameGotoRootValue = s.avm1GlobalProperty("_root");
        const auto frameGotoRoot = std::get_if<nsr::AvmObjectPtr>(&frameGotoRootValue);
        const auto frameGotoX = frameGotoRoot ? (*frameGotoRoot)->get("x")
                                              : nsr::AvmValue(std::monostate{});
        const auto frameGotoY = frameGotoRoot ? (*frameGotoRoot)->get("y")
                                              : nsr::AvmValue(std::monostate{});
        const auto frameGotoFrame = frameGotoRoot ? (*frameGotoRoot)->get("currentFrame")
                                                  : nsr::AvmValue(std::monostate{});
        const auto frameGotoChild = frameGotoRoot ? (*frameGotoRoot)->childAt(0)
                                                  : nsr::AvmObjectPtr{};
        const auto frameGotoChildFrame = frameGotoChild
                                             ? frameGotoChild->get("currentFrame")
                                             : nsr::AvmValue(std::monostate{});
        check(s.playable && frameGotoRoot && std::get_if<double>(&frameGotoX) &&
                  std::get<double>(frameGotoX) == 321. &&
                  std::get_if<double>(&frameGotoY) &&
                  std::get<double>(frameGotoY) == 1. &&
                  nsr::avmNumber(frameGotoFrame) == 2. &&
                  frameGotoChild && nsr::avmNumber(frameGotoChildFrame) == 1. &&
                  !nsr::avmTruthy(frameGotoChild->get("playing")),
              "A frame-script goto ran a newly placed child's entry before the script's Play");
        // NextFrame stops after selecting its destination, but the destination's
        // Play must run after the nested placement refresh drains its action queue.
        // The resumed root then enters frame 3 and stops there; applying NextFrame's
        // stop after that nested drain leaves the session parked while `playing` says
        // true and suppresses the frame-3 writes.
        const auto nestedNextFrameEntriesBeforeOpen = s.avm1FrameEntries;
        s.open(dir + "/avm1-nextframe-nested-destination-play-demo.swf");
        s.enqueueInput({"mousemove", 10., 10., false, 0});
        s.advance(0.);
        s.enqueueInput({"mouse", 10., 10., true, 0});
        s.advance(1. / (s.movie->swf.fps * s.speed));
        s.enqueueInput({"mouse", 10., 10., false, 0});
        s.advance(0.);
        const auto nestedNextFrameRootValue = s.avm1GlobalProperty("_root");
        const auto nestedNextFrameRoot = std::get_if<nsr::AvmObjectPtr>(
            &nestedNextFrameRootValue);
        const auto nestedNextFrameEntries = s.avm1FrameEntries -
                                            nestedNextFrameEntriesBeforeOpen;
        check(s.playable && nestedNextFrameRoot && *nestedNextFrameRoot &&
                  nsr::avmNumber((*nestedNextFrameRoot)->get("currentFrame")) == 3. &&
                  nestedNextFrameEntries == 2 &&
                  !nsr::avmTruthy((*nestedNextFrameRoot)->get("playing")) &&
                  nsr::avmNumber((*nestedNextFrameRoot)->get("x")) == 1. &&
                  nsr::avmNumber((*nestedNextFrameRoot)->get("y")) == 1.,
              "A nested destination drain let NextFrame stop override its queued Play");
        // A seeked clip's destination frame places a fresh child whose frame-1
        // placement places a nested grandchild. The destination entry must run
        // before both, and the nested grandchild's placement birth is local to
        // its own sprite: comparing it with the seeked clip's destination frame
        // ran it first. The three Stop scripts append digits 1/2/3 to _root.x.
        s.open(dir + "/avm1-nested-placement-entry-order-demo.swf");
        const auto nestedSeekRootValue = s.avm1GlobalProperty("_root");
        const auto nestedSeekRoot = std::get_if<nsr::AvmObjectPtr>(&nestedSeekRootValue);
        const auto nestedSeekX = nestedSeekRoot ? (*nestedSeekRoot)->get("x")
                                                : nsr::AvmValue(std::monostate{});
        const auto nestedSeekPValue = nestedSeekRoot ? (*nestedSeekRoot)->get("p")
                                                     : nsr::AvmValue(std::monostate{});
        const auto nestedSeekP = std::get_if<nsr::AvmObjectPtr>(&nestedSeekPValue);
        const auto nestedSeekMValue = nestedSeekP ? (*nestedSeekP)->get("m")
                                                  : nsr::AvmValue(std::monostate{});
        const auto nestedSeekM = std::get_if<nsr::AvmObjectPtr>(&nestedSeekMValue);
        const auto nestedSeekCValue = nestedSeekM ? (*nestedSeekM)->get("c")
                                                  : nsr::AvmValue(std::monostate{});
        const auto nestedSeekC = std::get_if<nsr::AvmObjectPtr>(&nestedSeekCValue);
        const auto nestedSeekGValue = nestedSeekC ? (*nestedSeekC)->get("g")
                                                  : nsr::AvmValue(std::monostate{});
        const auto nestedSeekG = std::get_if<nsr::AvmObjectPtr>(&nestedSeekGValue);
        check(s.playable && nestedSeekRoot && std::get_if<double>(&nestedSeekX) &&
                  std::get<double>(nestedSeekX) == 123. &&
                  nestedSeekM && nsr::avmNumber((*nestedSeekM)->get("currentFrame")) == 2. &&
                  !nsr::avmTruthy((*nestedSeekM)->get("playing")) &&
                  nestedSeekC && nsr::avmNumber((*nestedSeekC)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*nestedSeekC)->get("playing")) &&
                  nestedSeekG && nsr::avmNumber((*nestedSeekG)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*nestedSeekG)->get("playing")),
              "A nested fresh placement's local frame-1 birth ran before the seeked clip's destination entry");
        // A placement's instance name is not a script variable. The reference keeps
        // the two apart: a plain GetVariable/SetVariable name resolves through the
        // clip's scope, never through the display list, so a script that assigns
        // `egg = 1` and a child placed under the same name must not overwrite each
        // other. SnakeMania assigns egg-like names in an init frame, then places
        // them in a later one, and its Equals -> Not -> If guards read the number.
        s.open(dir + "/avm1-instance-name-variable-collision-swf4-demo.swf");
        for (int collisionTick = 0; collisionTick < 4; ++collisionTick)
            s.advance(0.04167);
        const auto collisionRootValue = s.avm1GlobalProperty("_root");
        const auto collisionRoot = std::get_if<nsr::AvmObjectPtr>(&collisionRootValue);
        const auto collisionX = collisionRoot ? (*collisionRoot)->get("x")
                                              : nsr::AvmValue(std::monostate{});
        const auto collisionY = collisionRoot ? (*collisionRoot)->get("y")
                                              : nsr::AvmValue(std::monostate{});
        const auto collisionEgg = collisionRoot ? (*collisionRoot)->get("egg")
                                                : nsr::AvmValue(std::monostate{});
        const auto collisionXNumber = std::get_if<double>(&collisionX);
        const auto collisionYNumber = std::get_if<double>(&collisionY);
        const auto collisionEggNumber = std::get_if<double>(&collisionEgg);
        check(s.playable && collisionRoot && collisionXNumber && *collisionXNumber == 11. &&
                  collisionYNumber && *collisionYNumber == 22. &&
                  collisionEggNumber && *collisionEggNumber == 1.,
              "A placed instance name collided with the clip's script variable of that name");
        // A button's action record runs relative to the clip that placed it, never the
        // button itself and never the stage. The fixture reproduces the idiom games use
        // to depend on that: the clip named `snake` writes `_level0:` + GetProperty(13
        // = `_name`, '') + 'dir', and the keyPress handler rebuilds the same name from
        // its own current target, so an equal read must skip the `_x` write. A handler
        // that ran relative to the stage would read `_level0:dir` and write the marker
        // onto `_root` instead.
        s.open(dir + "/avm1-button-keypress-parent-target-swf4-demo.swf");
        for (int buttonTick = 0; buttonTick < 2; ++buttonTick)
            s.advance(0.04167);
        const auto buttonStateBefore = s.debugScalarState();
        check(buttonStateBefore.value(QStringLiteral("avm1.clip._root.marker.x")).toDouble() == 7.,
              "A clip-level script could not read the variable its own target named");
        s.enqueueInput({"key:UP", 0, 0, true});
        s.advance(0.04167);
        const auto buttonState = s.debugScalarState();
        check(s.playable &&
                  buttonState.value(QStringLiteral("avm1.clip._root.snake.x")).toDouble() == 0. &&
                  buttonState.value(QStringLiteral("avm1.clip._root.snake.y")).toDouble() == 22. &&
                  buttonState.value(QStringLiteral("avm1.clip._root.marker.x")).toDouble() == 7. &&
                  buttonState.value(QStringLiteral("avm1.clip._root.x")).toDouble() == 0.,
              "AVM1 keyPress ran its action record relative to the stage instead of the placing clip");
        s.open(dir + "/avm1-button2-nested-target-keypress-swf4-demo.swf");
        s.resume();
        for (int nestedTargetTick = 0; nestedTargetTick < 10; ++nestedTargetTick)
            s.advance(0.04167);
        const auto nestedTargetBefore = s.avm1GlobalProperty("fired");
        check(s.playable && !std::get_if<double>(&nestedTargetBefore),
              "Nested keyPress target fixture fired before Space was pressed");
        s.enqueueInput({"key:SPACE", 0, 0, true});
        s.advance(0.);
        s.advance(0.04167);
        const auto nestedTargetAfter = s.avm1GlobalProperty("fired");
        check(std::get_if<double>(&nestedTargetAfter) &&
                  std::get<double>(nestedTargetAfter) == 1.,
              "A Space keyPress could not target a nested clip that persists across frame updates");
        s.open(dir + "/avm1-fresh-parent-rebinds-nested-subtree-demo.swf");
        s.resume();
        s.advance(0.04167);
        const auto nestedFreshEntryState = s.debugScalarState();
        check(s.playable &&
                  nestedFreshEntryState.value(QStringLiteral("avm1.root.mark")).toDouble() == 1.,
              "A nested child placed under a fresh parent did not run its frame-1 entry");
        // A frame-1 action can queue a self-Goto, then seek its parent to a frame
        // that removes it before the queued Stop drains. Ruffle skips actions for
        // clips removed after queueing; the detached child must not append its 3.
        s.open(dir + "/avm1-removed-clip-goto-stop-order-demo.swf");
        s.resume();
        s.advance(0.04167);
        const auto removedGotoState = s.debugScalarState();
        check(s.playable &&
                  removedGotoState.value(QStringLiteral("avm1.root.order")).toDouble() == 2. &&
                  removedGotoState.value(QStringLiteral("avm1.clip._root.parent.currentFrame"))
                          .toDouble() == 5. &&
                  !removedGotoState.contains(
                      QStringLiteral("avm1.clip._root.parent.source.currentFrame")),
              "A removed clip executed its queued self-Goto Stop action");
        s.open(dir + "/avm1-clone-nested-keypress-swf4-demo.swf");
        for (int cloneKeyTick = 0; cloneKeyTick < 2; ++cloneKeyTick)
            s.advance(0.04167);
        const auto cloneKeyBefore = s.avm1GlobalProperty("keyCount");
        check(s.playable && std::get_if<double>(&cloneKeyBefore) &&
                  std::get<double>(cloneKeyBefore) == 0.,
              "Clone-nested keyPress fixture did not initialize its counter");
        s.enqueueInput({"key:LEFT", 0, 0, true});
        s.advance(0.);
        const auto cloneKeyAfter = s.avm1GlobalProperty("keyCount");
        check(s.playable && std::get_if<double>(&cloneKeyAfter) &&
                  std::get<double>(cloneKeyAfter) == 1.,
              "A keyPress handler inside a runtime CloneSprite did not run");
        // The probe protocol's keyPress firing budget, pinned against the fixture's
        // SnakeMania-style CondKeyPress(32) toggle: the reference probe worker
        // (../RuffleTrace/core/examples/avm1_debug_worker.rs:582-591) answers a printable
        // token's press AND release with `TextInput`, so a down+up probe cycle runs the
        // handler exactly twice per cycle. The reference DESKTOP frontend
        // (../RuffleTrace/desktop/src/app.rs:283-297) emits `TextInput` only on Press, so
        // a GUI-shaped release (no `TextInput` carrier: InputEvent::hasTextInput false)
        // must run the handler once per cycle — a `pause = !pause` handler would otherwise
        // toggle back on release and only stay engaged while the key is held.
        s.open(dir + "/avm1-keypress-toggle-gui-release-swf4-demo.swf");
        for (int probeTick = 0; probeTick < 2; ++probeTick)
            s.advance(0.04167);
        for (int cycle = 0; cycle < 2; ++cycle) {
            s.enqueueInput({"key:SPACE", 0, 0, true});
            s.advance(0.);
            s.enqueueInput({"key:SPACE", 0, 0, false});
            s.advance(0.);
        }
        const auto probeToggleCount = s.avm1GlobalProperty("toggleCount");
        check(std::get_if<double>(&probeToggleCount) &&
                  std::get<double>(probeToggleCount) == 4.,
              "A printable keyPress counter did not fire twice per probe press+release cycle");
        for (int cycle = 0; cycle < 2; ++cycle) {
            s.enqueueInput({"key:SPACE", 0, 0, true, 0, true});
            s.advance(0.);
            s.enqueueInput({"key:SPACE", 0, 0, false, 0, false});
            s.advance(0.);
        }
        const auto guiToggleCount = s.avm1GlobalProperty("toggleCount");
        check(std::get_if<double>(&guiToggleCount) &&
                  std::get<double>(guiToggleCount) == 6.,
              "A GUI-shaped key release synthesized an extra keyPress firing");
        // AVM1 RandomNumber must follow the reference generator (avmplus MathUtils'
        // fast/pure pair), not a machine-local PRNG, so a shared seed makes both
        // players answer the same draws: five random(1000) calls give 754/318/477/488/855.
        qputenv("NSR_AVM1_RNG_SEED", "12345");
        nsr::AvmSession rngSession;
        rngSession.open(dir + "/avm1-random-number-shared-seed-demo.swf");
        rngSession.advance(0.034);
        qunsetenv("NSR_AVM1_RNG_SEED");
        const auto rngRootValue = rngSession.avm1GlobalProperty("_root");
        const auto rngRoot = std::get_if<nsr::AvmObjectPtr>(&rngRootValue);
        const double rngExpected[] = {754., 318., 477., 488., 855.};
        bool rngMatches = rngSession.playable && rngRoot;
        for (int rngIndex = 0; rngIndex < 5; ++rngIndex) {
            const auto drawn = rngMatches ? (*rngRoot)->get(QStringLiteral("r%1").arg(rngIndex + 1))
                                          : nsr::AvmValue(std::monostate{});
            const auto number = std::get_if<double>(&drawn);
            rngMatches = rngMatches && number && *number == rngExpected[rngIndex];
        }
        check(rngMatches,
              "AVM1 RandomNumber drifted from the reference generator under a shared seed");
        const auto rngX = rngRoot ? (*rngRoot)->get(QStringLiteral("x"))
                                  : nsr::AvmValue(std::monostate{});
        const auto rngY = rngRoot ? (*rngRoot)->get(QStringLiteral("y"))
                                  : nsr::AvmValue(std::monostate{});
        const auto rngXNumber = std::get_if<double>(&rngX);
        const auto rngYNumber = std::get_if<double>(&rngY);
        check(rngMatches && rngXNumber && *rngXNumber == 306. && rngYNumber && *rngYNumber == 970.,
              "AVM1 RandomNumber wrote display properties outside the reference sequence");
        // Gotos between frames with identical placements still run the destination
        // DoAction (the digit-encoded x) but leave the unchanged child at its own
        // frame 1 with a single y increment. The skip metric proves the equivalent
        // bind was actually reused instead of silently rebuilding the display list.
        nsr::AvmSession equivalentSession;
        equivalentSession.setExecutionMetricsEnabled(true);
        equivalentSession.open(dir + "/avm1-equivalent-frame-goto-demo.swf");
        equivalentSession.advance(0.034);
        const auto equivalentRootValue = equivalentSession.avm1GlobalProperty("_root");
        const auto equivalentRoot = std::get_if<nsr::AvmObjectPtr>(&equivalentRootValue);
        const auto equivalentParentValue = equivalentRoot
                                               ? (*equivalentRoot)->get("p")
                                               : nsr::AvmValue(std::monostate{});
        const auto equivalentParent = std::get_if<nsr::AvmObjectPtr>(&equivalentParentValue);
        const auto equivalentChildValue = equivalentParent
                                              ? (*equivalentParent)->get("d")
                                              : nsr::AvmValue(std::monostate{});
        const auto equivalentChild = std::get_if<nsr::AvmObjectPtr>(&equivalentChildValue);
        check(equivalentSession.playable && equivalentRoot && equivalentParent &&
                  equivalentChild && nsr::avmNumber((*equivalentRoot)->get("x")) == 1232. &&
                  nsr::avmNumber((*equivalentRoot)->get("y")) == 1. &&
                  nsr::avmNumber((*equivalentParent)->get("currentFrame")) == 2. &&
                  !nsr::avmTruthy((*equivalentParent)->get("playing")) &&
                  nsr::avmNumber((*equivalentChild)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*equivalentChild)->get("playing")) &&
                  equivalentSession.metrics.timelineBindSkips > 0,
              "An equivalent-frame goto changed frame-entry or child-playhead semantics");
        // One regular clip-frame DoAction can place a child and seek a sibling with
        // NextFrame and its own child with GotoFrame. The entries must execute in
        // that order (1, 2, 3) after the seeking script's Stop; treating NextFrame as
        // a bare currentFrame write or running the new child inline breaks leo56's
        // `a.zlinks` / z1 / a.a cycle.
        s.open(dir + "/avm1-frame-script-queue-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto queueOrderRootValue = s.avm1GlobalProperty("_root");
        const auto queueOrderRoot = std::get_if<nsr::AvmObjectPtr>(&queueOrderRootValue);
        const auto queueOrderA = queueOrderRoot ? (*queueOrderRoot)->get("a")
                                                : nsr::AvmValue(std::monostate{});
        const auto queueOrderAPtr = std::get_if<nsr::AvmObjectPtr>(&queueOrderA);
        const auto queueOrderP = queueOrderRoot ? (*queueOrderRoot)->get("p")
                                                : nsr::AvmValue(std::monostate{});
        const auto queueOrderPPtr = std::get_if<nsr::AvmObjectPtr>(&queueOrderP);
        const auto queueOrderNewChild = queueOrderAPtr ? (*queueOrderAPtr)->get("n")
                                                       : nsr::AvmValue(std::monostate{});
        const auto queueOrderNewChildPtr = std::get_if<nsr::AvmObjectPtr>(&queueOrderNewChild);
        check(s.playable && queueOrderRoot &&
                  nsr::avmNumber((*queueOrderRoot)->get("x")) == 123. &&
                  queueOrderAPtr && nsr::avmNumber((*queueOrderAPtr)->get("currentFrame")) == 2. &&
                  queueOrderPPtr && nsr::avmNumber((*queueOrderPPtr)->get("currentFrame")) == 2. &&
                  queueOrderNewChildPtr &&
                  nsr::avmNumber((*queueOrderNewChildPtr)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*queueOrderNewChildPtr)->get("playing")),
              "A clip frame script queued its new child, NextFrame, and GotoFrame entries out of order");
        // Two sibling DoAction tags on the same frame share one action queue: BOTH tags
        // finish before the gotos they queued drain. Draining after the first tag gives
        // x=938 instead of the reference's x=398 (leo56's sprite 408 frame 775).
        s.open(dir + "/avm1-sibling-doaction-goto-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto siblingRootValue = s.avm1GlobalProperty("_root");
        const auto siblingRoot = std::get_if<nsr::AvmObjectPtr>(&siblingRootValue);
        check(s.playable && siblingRoot &&
                  nsr::avmNumber((*siblingRoot)->get("x")) == 398.,
              "A clip frame drained its first sibling DoAction's goto before the second tag ran");
        s.open(dir + "/avm1-root-sibling-doaction-goto-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto rootSiblingValue = s.avm1GlobalProperty("_root");
        const auto rootSibling = std::get_if<nsr::AvmObjectPtr>(&rootSiblingValue);
        check(s.playable && rootSibling &&
                  nsr::avmNumber((*rootSibling)->get("x")) == 398.,
              "A root frame drained its first sibling DoAction's goto before the second tag ran");
        // A child goto builds the destination display list first, but the reference queues the
        // destination DoAction between children first placed on earlier frames and children first
        // placed ON the destination frame. The fixture walks p (x=1), the destination script
        // (x=12), then n (x=123); placing the parent entry ahead of both children gives x=213.
        s.open(dir + "/avm1-child-goto-destination-entry-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto gotoEntryRootValue = s.avm1GlobalProperty("_root");
        const auto gotoEntryRoot = std::get_if<nsr::AvmObjectPtr>(&gotoEntryRootValue);
        const auto gotoEntryAValue = gotoEntryRoot ? (*gotoEntryRoot)->get("a")
                                                    : nsr::AvmValue(std::monostate{});
        const auto gotoEntryA = std::get_if<nsr::AvmObjectPtr>(&gotoEntryAValue);
        const auto gotoEntryPValue = gotoEntryA ? (*gotoEntryA)->get("p")
                                                 : nsr::AvmValue(std::monostate{});
        const auto gotoEntryP = std::get_if<nsr::AvmObjectPtr>(&gotoEntryPValue);
        const auto gotoEntryNValue = gotoEntryA ? (*gotoEntryA)->get("n")
                                                 : nsr::AvmValue(std::monostate{});
        const auto gotoEntryN = std::get_if<nsr::AvmObjectPtr>(&gotoEntryNValue);
        check(s.playable && gotoEntryRoot && nsr::avmNumber((*gotoEntryRoot)->get("x")) == 123. &&
                  gotoEntryA && nsr::avmNumber((*gotoEntryA)->get("currentFrame")) == 3. &&
                  gotoEntryP && nsr::avmNumber((*gotoEntryP)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*gotoEntryP)->get("playing")) &&
                  gotoEntryN && nsr::avmNumber((*gotoEntryN)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*gotoEntryN)->get("playing")),
              "A child goto queued its destination frame entry outside the display-list bind order");
        // A goto past the last authored frame parks the playhead on that last frame but does
        // not run its DoAction. x=13 keeps the seeking script's own writes; x=132 means NSR
        // queued the clamped frame-2 entry after the script (leo56's `ausg` step-28 jump).
        s.open(dir + "/avm1-child-goto-past-last-frame-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto clampedRootValue = s.avm1GlobalProperty("_root");
        const auto clampedRoot = std::get_if<nsr::AvmObjectPtr>(&clampedRootValue);
        const auto clampedAValue = clampedRoot ? (*clampedRoot)->get("a")
                                               : nsr::AvmValue(std::monostate{});
        const auto clampedA = std::get_if<nsr::AvmObjectPtr>(&clampedAValue);
        check(s.playable && clampedRoot && nsr::avmNumber((*clampedRoot)->get("x")) == 13. &&
                  clampedA && nsr::avmNumber((*clampedA)->get("currentFrame")) == 2.,
              "A clamped child goto ran the last frame's DoAction");
        // Already-placed siblings enter from the reference's prepend-on-instantiation list:
        // the newer `b` appends 2 before the older `a` appends 1. Instantiation order gives
        // x=12 instead of 21 (leo56's `beam` frame 9 ahead of `a` frame 40 at step 199).
        // The two intervening child frames keep both clips on the existing-sibling path;
        // the container stays on frame 1 while its children advance.
        s.open(dir + "/avm1-existing-sibling-frame-script-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto siblingOrderRootValue = s.avm1GlobalProperty("_root");
        const auto siblingOrderRoot = std::get_if<nsr::AvmObjectPtr>(&siblingOrderRootValue);
        const auto siblingOrderPValue = siblingOrderRoot ? (*siblingOrderRoot)->get("p")
                                                         : nsr::AvmValue(std::monostate{});
        const auto siblingOrderP = std::get_if<nsr::AvmObjectPtr>(&siblingOrderPValue);
        const auto siblingOrderAValue = siblingOrderP ? (*siblingOrderP)->get("a")
                                                      : nsr::AvmValue(std::monostate{});
        const auto siblingOrderA = std::get_if<nsr::AvmObjectPtr>(&siblingOrderAValue);
        const auto siblingOrderBValue = siblingOrderP ? (*siblingOrderP)->get("b")
                                                      : nsr::AvmValue(std::monostate{});
        const auto siblingOrderB = std::get_if<nsr::AvmObjectPtr>(&siblingOrderBValue);
        check(s.playable && siblingOrderRoot &&
                  nsr::avmNumber((*siblingOrderRoot)->get("x")) == 21. &&
                  siblingOrderP && nsr::avmNumber((*siblingOrderP)->get("currentFrame")) == 1. &&
                  siblingOrderA && nsr::avmNumber((*siblingOrderA)->get("currentFrame")) == 3. &&
                  siblingOrderB && nsr::avmNumber((*siblingOrderB)->get("currentFrame")) == 3.,
              "Existing sibling frame scripts ran in instantiation order");
        // A child first placed on an old authored frame can start its playhead much later in
        // the Player clock. Its first-frame entry belongs after the placing clip's queued
        // frame action: `a` appends 2, then fresh `z` appends 1. Grouping z by its old
        // placement birth gives x=12 instead of 21 (leo56's `a` frame 61 before `a.zlinks`).
        s.open(dir + "/avm1-fresh-playhead-entry-order-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto freshPlayheadRootValue = s.avm1GlobalProperty("_root");
        const auto freshPlayheadRoot = std::get_if<nsr::AvmObjectPtr>(&freshPlayheadRootValue);
        const auto freshPlayheadAValue = freshPlayheadRoot ? (*freshPlayheadRoot)->get("a")
                                                           : nsr::AvmValue(std::monostate{});
        const auto freshPlayheadA = std::get_if<nsr::AvmObjectPtr>(&freshPlayheadAValue);
        const auto freshPlayheadZValue = freshPlayheadA ? (*freshPlayheadA)->get("z")
                                                        : nsr::AvmValue(std::monostate{});
        const auto freshPlayheadZ = std::get_if<nsr::AvmObjectPtr>(&freshPlayheadZValue);
        check(s.playable && freshPlayheadRoot &&
                  nsr::avmNumber((*freshPlayheadRoot)->get("x")) == 21. &&
                  freshPlayheadA &&
                  nsr::avmNumber((*freshPlayheadA)->get("currentFrame")) == 3. &&
                  !nsr::avmTruthy((*freshPlayheadA)->get("playing")) &&
                  freshPlayheadZ &&
                  nsr::avmNumber((*freshPlayheadZ)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*freshPlayheadZ)->get("playing")),
              "A freshly started child entry ran ahead of its placing clip's frame script");
        // A fresh grandchild inherits the placing parent's execution-list slot. Its frame-1
        // entry must not outrank the existing parent's DoAction (x=312 from the newer
        // grandchild sequence), nor the fresh child that placed it (leo56's b frame 730).
        s.open(dir + "/avm1-existing-parent-fresh-nested-entry-order-demo.swf");
        for (int tick = 0; tick < 4; ++tick)
            s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto nestedRootValue = s.avm1GlobalProperty("_root");
        const auto nestedRoot = std::get_if<nsr::AvmObjectPtr>(&nestedRootValue);
        const auto nestedParentValue = nestedRoot ? (*nestedRoot)->get("p")
                                                  : nsr::AvmValue(std::monostate{});
        const auto nestedParent = std::get_if<nsr::AvmObjectPtr>(&nestedParentValue);
        const auto nestedChildValue = nestedParent ? (*nestedParent)->get("c")
                                                   : nsr::AvmValue(std::monostate{});
        const auto nestedChild = std::get_if<nsr::AvmObjectPtr>(&nestedChildValue);
        const auto nestedGrandchildValue = nestedChild ? (*nestedChild)->get("g")
                                                       : nsr::AvmValue(std::monostate{});
        const auto nestedGrandchild = std::get_if<nsr::AvmObjectPtr>(&nestedGrandchildValue);
        check(s.playable && nestedRoot &&
                  nsr::avmNumber((*nestedRoot)->get("x")) == 123. &&
                  nestedParent &&
                  nsr::avmNumber((*nestedParent)->get("currentFrame")) == 2. &&
                  !nsr::avmTruthy((*nestedParent)->get("playing")) &&
                  nestedChild &&
                  nsr::avmNumber((*nestedChild)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*nestedChild)->get("playing")) &&
                  nestedGrandchild &&
                  nsr::avmNumber((*nestedGrandchild)->get("currentFrame")) == 1. &&
                  !nsr::avmTruthy((*nestedGrandchild)->get("playing")),
              "A fresh grandchild's frame entry ran ahead of its placing parent's script");
        // The debug position pair lives on the same integer-Twips grid (cf21): three nested
        // placements each scaled by 57044/65536 at tx 260 twips answer 260 -> 486 -> 683
        // twips (13 / 24.3 / 34.15 px), not the float chain's 34.164647216796875 (leo56's
        // `bl.x` 316.84999999999997 against 316.85, `@13.x` 146.95000000000002 against 146.95).
        s.open(dir + "/avm1-debug-position-twip-grid-demo.swf");
        for (int tick = 0; tick < 1; ++tick)
            s.advance(0.034);
        const auto positionGridState = s.debugScalarState();
        check(positionGridState.value(QStringLiteral("avm1.clip._root.instance1#1.x")).toDouble() == 13. &&
                  positionGridState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.x")).toDouble() == 24.3 &&
                  positionGridState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.instance3#1.x")).toDouble() == 34.15 &&
                  positionGridState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.instance3#1.y")).toDouble() == 34.15,
              "The debug position pair kept the float accumulation instead of the twip grid");
        // The debug scale triple decomposes the node's LOCAL matrix while x/y stay global (cf22):
        // a chain of distinct per-level placement scales answers 0.87042236328125 / 0.5 /
        // 0.70001220703125, not the accumulated product's 0.8704 / 0.4352 / 0.3046 (leo56's
        // `a#45.@1` scale 1.0 against NSR's accumulated 1.16595458984375 = 76417/65536).
        s.open(dir + "/avm1-debug-placement-local-scale-demo.swf");
        for (int tick = 0; tick < 1; ++tick)
            s.advance(0.034);
        const auto localScaleState = s.debugScalarState();
        check(localScaleState.value(QStringLiteral("avm1.clip._root.instance1#1.scaleX")).toDouble() == 0.87042236328125 &&
                  localScaleState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.scaleX")).toDouble() == 0.5 &&
                  localScaleState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.instance3#1.scaleX")).toDouble() == 0.70001220703125 &&
                  localScaleState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.instance3#1.scaleY")).toDouble() == 0.70001220703125,
              "The debug scale triple kept the accumulated chain instead of the local placement scale");
        // A placement's matrix composes local-then-parent: the parent's translation is NOT scaled
        // by the child's matrix. leo56's depth-13 child answered 2937.3157 twips against the
        // reference's exact 2939 = 13 + 2926 because the engine multiplied parentWorld * placement
        // (13 * 0.8704376220703125 + 2926). cf14 pins the reference order: the container sits at
        // tx 13px, its frame-2 Move+matrix re-matrices q with a=d=57044/65536 and tx 2926 twips,
        // so q.x reads (260 + 2926) / 20 = 159.3 px, not 157.6157890869140625.
        s.open(dir + "/avm1-placement-matrix-order-demo.swf");
        // The root's authored gotoAndPlay re-binds frame 2, then the stage plays on, so
        // the container steps exactly one frame per Player frame on the monotonic clock
        // (the reference's enter_frame runs every placed clip's run_frame once per frame
        // regardless of the goto's rewritten session tick): the frame-2 Move|HasMatrix
        // lands on the ODD advance phase (cf31 duel: q.x 159.3 with the Move applied,
        // 13.0 with the frame-1 identity; the sweep's 4-tick stage answers 13.0 because
        // the worker primes frame 1 first, so six advances here share that identity
        // phase and the Move-phase composition stays pinned by the duel evidence).
        for (int tick = 0; tick < 6; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto matOrderRootValue = s.avm1GlobalProperty("_root");
        const auto matOrderRoot = std::get_if<nsr::AvmObjectPtr>(&matOrderRootValue);
        const auto matOrderMValue = matOrderRoot && *matOrderRoot
                                     ? (*matOrderRoot)->get("m")
                                     : nsr::AvmValue(std::monostate{});
        const auto matOrderM = std::get_if<nsr::AvmObjectPtr>(&matOrderMValue);
        const auto matOrderQValue = matOrderM && *matOrderM
                                     ? (*matOrderM)->get("q")
                                     : nsr::AvmValue(std::monostate{});
        const auto matOrderQ = std::get_if<nsr::AvmObjectPtr>(&matOrderQValue);
        const auto matOrderQX = s.debugScalarState().value("avm1.clip._root.m.q.x").toDouble(-1.);
        check(s.playable && matOrderM && *matOrderM && matOrderQ && *matOrderQ &&
                  nsr::avmNumber((*matOrderQ)->get("x")) == 0. &&
                  std::abs(matOrderQX - 13.0) < 1e-9,
              "The goto-hijacked child clock left the container off its frame-1 identity phase (the reference's enter_frame steps placed clips once per Player frame; the sweep's 4-tick stage answers 13.0, and the Move-phase 159.3 composition is pinned by the cf31 duel)");
        const auto matOrderQPlaying = matOrderQ && *matOrderQ
                                          ? (*matOrderQ)->get("playing")
                                          : nsr::AvmValue(std::monostate{});
        check(s.playable && matOrderQ && *matOrderQ && !nsr::avmTruthy(matOrderQPlaying),
              "A one-frame placed clip stops at its only frame instead of looping (the reference's determine_next_frame returns Same when frames_loaded <= 1)");
        // RemoveObject2 (tag 28) takes the depth AND its whole subtree off the display list:
        // leo56's `b` removed at instance1 frame 40 left NSR answering `b#1.@1` for hundreds of
        // ticks (60 nsr-only keys at d70). cf15's root DoAction SetTarget b + GotoFrame(1) seeks
        // b to its own frame-2 RemoveObject2 (depth 5), which drops c; the refresh must unplace
        // c AND d (d only through the subtree walk, since it never descends into an unplaced child)
        // while b stays placed.
        s.open(dir + "/avm1-removeobject2-subtree-lifetime-demo.swf");
        for (int tick = 0; tick < 2; ++tick)
            s.advance(1. / s.movie->swf.fps);
        const auto remRootValue = s.avm1GlobalProperty("_root");
        const auto remRoot = std::get_if<nsr::AvmObjectPtr>(&remRootValue);
        const auto remB = remRoot && *remRoot
                             ? (*remRoot)->childAt(0)
                             : nsr::AvmObjectPtr{};
        const auto remC = remB
                             ? remB->childAt(0)
                             : nsr::AvmObjectPtr{};
        const auto remD = remC
                             ? remC->childAt(0)
                             : nsr::AvmObjectPtr{};
        const auto remBPlaced = remB
                                    ? remB->get("__timelinePlaced")
                                    : nsr::AvmValue(std::monostate{});
        const auto remCPlaced = remC
                                    ? remC->get("__timelinePlaced")
                                    : nsr::AvmValue(std::monostate{});
        const auto remDPlaced = remD
                                    ? remD->get("__timelinePlaced")
                                    : nsr::AvmValue(std::monostate{});
        check(s.playable && remB && remC && remD &&
                  nsr::avmTruthy(remBPlaced) && !nsr::avmTruthy(remCPlaced) &&
                  !nsr::avmTruthy(remDPlaced),
              "RemoveObject2 left the removed instance or its subtree placed on the debug surface");
        // A bare SetTarget name resolves inside the executing clip's own context, not by the
        // nearest match further up: Adobe's sprite-name table (`docs/swf-spec-19.txt:5597-5602`)
        // reads `Bert` as SpriteA1 seen "from SpriteA" while `/Jack/Bert` is the absolute path
        // from the main file, and PlaceObject2's optional Name string is what makes a placement
        // reachable for SetTarget at all (`docs/swf-spec-19.txt:927`, `:5574-5576`). So a name
        // authored at two levels is two different targets: the unnamed container's own `a`
        // (character 94) takes this frame's GotoFrame seek, the main file's `a` (character 91)
        // keeps its authored frame. That unnamed level is exactly what leo56 authors, and the
        // reference names it `_level0.instance3` so the seek and the `../` hop resolve.
        s.open(dir + "/avm1-duplicate-name-unnamed-container-demo.swf");
        const auto duplicateNameRootValue = s.avm1GlobalProperty("_root");
        const auto duplicateNameRoot = std::get_if<nsr::AvmObjectPtr>(&duplicateNameRootValue);
        const auto duplicateNameStageAValue = duplicateNameRoot && *duplicateNameRoot
                                                 ? (*duplicateNameRoot)->get("a")
                                                 : nsr::AvmValue(std::monostate{});
        const auto duplicateNameStageA = std::get_if<nsr::AvmObjectPtr>(&duplicateNameStageAValue);
        const auto duplicateNameContainer = duplicateNameRoot && *duplicateNameRoot
                                               ? (*duplicateNameRoot)->childAt(1)
                                               : nsr::AvmObjectPtr{};
        const auto duplicateNameChildA = duplicateNameContainer
                                            ? duplicateNameContainer->childAt(0)
                                            : nsr::AvmObjectPtr{};
        const auto duplicateNameStageFrame = duplicateNameStageA && *duplicateNameStageA
                                                ? (*duplicateNameStageA)->get("currentFrame")
                                                : nsr::AvmValue(std::monostate{});
        const auto duplicateNameChildFrame = duplicateNameChildA
                                                ? duplicateNameChildA->get("currentFrame")
                                                : nsr::AvmValue(std::monostate{});
        check(s.playable && duplicateNameChildA &&
                  nsr::avmNumber(duplicateNameChildFrame) == 3.,
                  "AVM1 SetTarget inside an unnamed container left the container's own sibling unseeked");
        check(duplicateNameStageA && *duplicateNameStageA &&
                  nsr::avmNumber(duplicateNameStageFrame) == 1.,
                  "AVM1 SetTarget inside an unnamed container seeked the same-named clip further up");
        // The two `a` squares render apart on the stage, so the display list itself answers which
        // placement the seek moved: the container's square at the origin is green (frame 3) and
        // the main file's square at 200,100 px stays blue (frame 1).
        const auto duplicateNameFrame = s.renderFrame({650, 550});
        check(duplicateNameFrame.pixelColor(20, 20) == QColor(40, 200, 40) &&
                  duplicateNameFrame.pixelColor(220, 120) == QColor(55, 201, 235),
                  "AVM1 duplicate-name SetTarget moved the wrong `a` placement on the display list");
        // Same-named siblings must not collapse onto one debug-state key: the root places two
        // clips both named `twin` (depth 1 = character 91, depth 5 = character 92), so the
        // widened `path#depth` key answers each placement on its own -- placement depths are
        // unique among siblings -- while the collapsed path key answers the LOWEST-depth one,
        // the placement the reference's `child_by_name` resolves to
        // (`../RuffleTrace/core/src/display_object/container.rs:841-869`). leo56's container 234
        // authors `a` at three depths, and last-writer-wins on the shared `_root.instance3.a`
        // key hid which placement the duel was reading.
        s.open(dir + "/avm1-duplicate-name-depth-keys-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto depthKeyState = s.debugScalarState();
        check(depthKeyState.value(QStringLiteral("avm1.clip._root.twin#1.characterId")).toDouble() == 91. &&
                  depthKeyState.value(QStringLiteral("avm1.clip._root.twin#5.characterId")).toDouble() == 92. &&
                  depthKeyState.value(QStringLiteral("avm1.clip._root.twin.characterId")).toDouble() == 91. &&
                  depthKeyState.value(QStringLiteral("avm1.clip._root.twin#1.@1.characterId")).toDouble() == 1. &&
                  depthKeyState.contains(QStringLiteral("avm1.clip._root.twin#1.depth")) &&
                  depthKeyState.contains(QStringLiteral("avm1.clip._root.twin#5.depth")),
                  "AVM1 same-named placements collapsed onto one debug-state key instead of answering name#depth keys");
        s.open(dir + "/avm1-nested-duplicate-target-variable-write-demo.swf");
        s.advance(1. / (s.movie->swf.fps * s.speed));
        const auto nestedTargetWriteState = s.debugScalarState();
        check(nestedTargetWriteState.value(
                  QStringLiteral("avm1.clip._root.brick#1.face#1.currentFrame")).toDouble() == 5. &&
                  nestedTargetWriteState.value(
                  QStringLiteral("avm1.clip._root.brick#5.face#1.currentFrame")).toDouble() == 1.,
              "AVM1 nested target-variable write did not resolve the lowest-depth duplicate name");
        s.open(dir + "/avm1-nested-target-variable-navigation-order-demo.swf");
        s.enqueueInput({"mousemove", 10., 10., false});
        s.advance(0.);
        s.enqueueInput({"mouse", 10., 10., true});
        s.advance(0.);
        s.enqueueInput({"mouse", 10., 10., false});
        s.advance(0.);
        const auto navigationTargetWriteState = s.debugScalarState();
        check(navigationTargetWriteState.value(
                  QStringLiteral("avm1.clip._root.brick#1.face#1.currentFrame")).toDouble() == 5. &&
                  navigationTargetWriteState.value(
                  QStringLiteral("avm1.clip._root.brick#5.face#1.currentFrame")).toDouble() == 1. &&
                  navigationTargetWriteState.value(
                  QStringLiteral("avm1.root.pathRead")).toDouble() == 5.,
              "AVM1 destination-frame root write ran after its placed face entry action");
        // The per-instance FIELD set matches the reference worker's: the playhead pair belongs
        // only to movie clips (the nameless shape inside `twin#1` has no playhead — `movie_clip.rs`
        // carries it, the graphic variants do not), `name` is not a display field the surface
        // answers at all (the widened key already carries the authored identity), and script
        // bounds answer from the ACTIVE timeline frame even when no script ever read `_width`,
        // the same `characterBounds(characterId, currentFrame-1)` read the `_width` built-in
        // uses — leo56's `ausg`, `bl` and `display` answered nothing while the reference
        // answered their frame bounds.
        check(!depthKeyState.contains(QStringLiteral("avm1.clip._root.twin#1.@1.currentFrame")) &&
                  !depthKeyState.contains(QStringLiteral("avm1.clip._root.twin#1.@1.playing")) &&
                  !depthKeyState.contains(QStringLiteral("avm1.clip._root.twin#1.name")) &&
                  depthKeyState.value(QStringLiteral("avm1.clip._root.twin#1.width")).toDouble() > 0. &&
                  depthKeyState.value(QStringLiteral("avm1.clip._root.twin#1.height")).toDouble() > 0. &&
                  depthKeyState.contains(QStringLiteral("avm1.clip._root.twin#1.currentFrame")),
                  "AVM1 debug-state field set disagreed with the reference's playhead and bounds rules");
        // The AVM1 auto-naming sites include movie clips, buttons, and EditText:
        // `set_default_instance_name` runs for `movie_clip.rs:2824`, `avm1_button.rs:275`,
        // and `edit_text.rs:2577` (static shape/text/morph/bitmap/video variants guard on
        // `is_action_script_3()`), so leo56's unnamed buttons at container depths 71 (id 190)
        // and 79 (id 72) answer `instance16`/`instance11` in the reference and the button
        // children inside ids 64/67/70/75/85/91 consume `instance6/8/10/13/14/15` before the
        // sprites behind them take 5/7/9/12 — the reference instantiates a clip's frame children
        // while ADDING the clip, so the add order is depth-first. Here the unnamed sprite at
        // root depth 1 answers `instance1`, the unnamed DefineButton2 inside ITS timeline answers
        // `instance2` right behind it (a batched sibling sweep would number the root's next
        // sibling `instance2` and leave the button for later), the button answers NO playhead
        // pair — the reference answers `currentFrame`/`playing` only for movie clips — and the
        // empty sprite at root depth 2 answers `instance3` with the bounds pair at 0 rather
        // than omitting it: the reference worker answers `node.bounds(Script)` for every placed
        // node, and leo56's `ausg`, `bl`, `buch`, `display`, `es` and `grr` answer 0 at their
        // current frames while our static walk came back empty.
        s.open(dir + "/avm1-unnamed-button-instance-naming-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto buttonNamingState = s.debugScalarState();
        check(buttonNamingState.value(QStringLiteral("avm1.clip._root.instance1#1.characterId")).toDouble() == 95. &&
                  buttonNamingState.value(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.characterId")).toDouble() == 94. &&
                  buttonNamingState.contains(QStringLiteral("avm1.clip._root.instance1#1.currentFrame")) &&
                  !buttonNamingState.contains(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.currentFrame")) &&
                  !buttonNamingState.contains(QStringLiteral("avm1.clip._root.instance1#1.instance2#1.playing")) &&
                  buttonNamingState.contains(QStringLiteral("avm1.clip._root.instance3#2.width")) &&
                  buttonNamingState.contains(QStringLiteral("avm1.clip._root.instance3#2.height")) &&
                  buttonNamingState.value(QStringLiteral("avm1.clip._root.instance3#2.width")).toDouble() == 0. &&
                  buttonNamingState.value(QStringLiteral("avm1.clip._root.instance3#2.height")).toDouble() == 0. &&
                  buttonNamingState.contains(QStringLiteral("avm1.clip._root.currentFrame")) &&
                  buttonNamingState.contains(QStringLiteral("avm1.clip._root.playing")) &&
                  buttonNamingState.contains(QStringLiteral("avm1.clip._root.x")) &&
                  buttonNamingState.value(QStringLiteral("avm1.clip._root.depth")).toDouble() == 0.,
                  "AVM1 nested unnamed button took no depth-first handle, answered a playhead pair, the empty sprite omitted its bounds pair, or the root answered no canon field set");
        s.open(dir + "/avm1-button-state-instance-naming-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto buttonStateNamingState = s.debugScalarState();
        check(buttonStateNamingState.value(
                  QStringLiteral("avm1.clip._root.instance1#1.characterId")).toDouble() == 206. &&
                  buttonStateNamingState.value(
                  QStringLiteral("avm1.clip._root.instance5#2.characterId")).toDouble() == 209.,
              "AVM1 Button2 Up/hit-area children and the Up child's first-frame clip did not spend handles depth-first");
        s.open(dir + "/avm1-button-state-child-frame-script-demo.swf");
        const auto buttonStateChildFirstEntry = s.debugScalarState();
        check(buttonStateChildFirstEntry.value(
                  QStringLiteral("avm1.clip._root.x")).toDouble() == 1. &&
                  buttonStateChildFirstEntry.value(
                  QStringLiteral("avm1.clip._root.y")).toDouble() == 7.,
              "AVM1 Button2 state-child frame 1 did not enter its nested MovieClip immediately");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto buttonStateChildFrameScripts = s.debugScalarState();
        check(buttonStateChildFrameScripts.value(
                  QStringLiteral("avm1.clip._root.x")).toDouble() == 123.,
              "AVM1 Button2 Up-state MovieClip did not keep advancing its frame scripts after its initial entry");
        s.open(dir + "/avm1-button-state-child-stop-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto buttonStateChildStopped = s.debugScalarState();
        check(buttonStateChildStopped.value(
                  QStringLiteral("avm1.clip._root.x")).toDouble() == 1.,
              "AVM1 Button2 Up-state MovieClip advanced past its Stop action");
        s.open(dir + "/avm1-edittext-instance-naming-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto editTextNamingState = s.debugScalarState();
        check(editTextNamingState.value(
                  QStringLiteral("avm1.clip._root.instance1#1.characterId")).toDouble() == 220. &&
                  editTextNamingState.value(
                  QStringLiteral("avm1.clip._root.instance2#2.characterId")).toDouble() == 222. &&
                  editTextNamingState.value(
                  QStringLiteral("avm1.clip._root.instance3#3.characterId")).toDouble() == 221.,
              "AVM1 EditText did not take its authored-order handle before the following Button and MovieClip");
        s.open(dir + "/avm1-edittext-button-state-cycle-demo.swf");
        s.advance(1. / (s.movie->swf.fps * s.speed));
        const auto initialButtonCycleFrame =
            s.debugScalarState().value(QStringLiteral("avm1.clip._root.currentFrame")).toInt();
        check(initialButtonCycleFrame >= 1 && initialButtonCycleFrame < 3,
              "AVM1 focused-EditText Button2 cycle fixture did not start before its counter probe");
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.);
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.);
        s.enqueueInput({"mousemove", 70, 10, false});
        s.advance(0.);
        s.enqueueInput({"mouse", 70, 10, true});
        s.advance(0.);
        s.advance(3. / (s.movie->swf.fps * s.speed));
        s.enqueueInput({"mouse", 70, 10, false});
        s.advance(0.);
        const auto editTextButtonCycleState = s.debugScalarState();
        check(editTextButtonCycleState.value(
                  QStringLiteral("avm1.clip._root.instance5#3.characterId")).toDouble() == 225.,
              "AVM1 Button2 did not spend a fresh child handle on focused-EditText RollOut/DragOver");
        // The player-wide `instanceN` counter is spent while scanning each frame's
        // PlaceObject TAGS, not while walking NSR's depth-keyed display list. Mirroring
        // alcohol&ammo's depth-44-then-42 opening with depths 4 then 1 here, the two
        // unnamed buttons answer `instance1`=#4/id95 and `instance2`=#1/id94; a
        // depth-sorted name walk swaps them and breaks every script handle that
        // resolves those names.
        // A NAMED placement is a naming stop but not a recursion stop: the reference
        // instantiates the child and runs ITS first frame (placements included) while
        // adding it (instantiate_child -> run first frame at the placement,
        // ../RuffleTrace core/src/display_object/movie_clip.rs:1566), so the add-order
        // counter runs depth-first THROUGH the named subtree: rabbitkiller's named
        // `schild` spends `instance2` for its child before the root tag at depth 113
        // takes `instance8`. The named box at depth 1 places the unnamed sprite 96
        // inside its timeline, which must answer `instance1` BEFORE the root's own
        // unnamed sprite at depth 2 answers `instance2`; NSR's root-sibling sweep
        // answered `instance1#2` at the root and left the box's child `instance2#1`.
        s.open(dir + "/avm1-named-parent-subtree-instance-order-swf4-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto namedParentNamingState = s.debugScalarState();
        check(namedParentNamingState.value(QStringLiteral("avm1.clip._root.box#1.characterId")).toDouble() == 95. &&
                  namedParentNamingState.value(QStringLiteral("avm1.clip._root.box#1.instance1#1.characterId")).toDouble() == 96. &&
                  namedParentNamingState.value(QStringLiteral("avm1.clip._root.instance2#2.characterId")).toDouble() == 96. &&
                  !namedParentNamingState.contains(QStringLiteral("avm1.clip._root.instance1#2.characterId")) &&
                  !namedParentNamingState.contains(QStringLiteral("avm1.clip._root.box#1.instance2#1.characterId")),
              "A named placement's subtree was numbered after the root's later tags instead of depth-first at its instantiation");
        s.open(dir + "/avm1-authored-order-instance-naming-demo.swf");
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto authoredNamingState = s.debugScalarState();
        check(authoredNamingState.value(QStringLiteral("avm1.clip._root.instance1#4.characterId")).toDouble() == 95. &&
                  authoredNamingState.value(QStringLiteral("avm1.clip._root.instance1#4.depth")).toDouble() == 4. &&
                  authoredNamingState.value(QStringLiteral("avm1.clip._root.instance2#1.characterId")).toDouble() == 94. &&
                  authoredNamingState.value(QStringLiteral("avm1.clip._root.instance2#1.depth")).toDouble() == 1. &&
                  !authoredNamingState.contains(QStringLiteral("avm1.clip._root.instance1#4.currentFrame")) &&
                  !authoredNamingState.contains(QStringLiteral("avm1.clip._root.instance2#1.currentFrame")),
              "Unnamed buttons were numbered by display-list depth instead of authored PlaceObject order");
        // A placement authored without a Name string is still the context its own actions run
        // in, so the parent hop out of it lands on the timeline that placed it: Adobe names the
        // hop itself (`docs/swf-spec-19.txt:5598`, "`../` targets the main file from SpriteA")
        // and the Name string is only what makes a placement reachable from outside it
        // (`docs/swf-spec-19.txt:927`, `:5574-5576`). leo56's root places such an unnamed
        // container -- the reference names it `_level0.instance3` -- and that container's frame-1
        // actions hop out with SetTarget "../" before their seek, where our runtime had answered
        // `resolved=undefined character=0`. Two nested unnamed levels separate the instance model
        // from a flattened context model that gets one hop right by accident, so the seek must
        // move the MIDDLE timeline to frame 2 while the root keeps frame 1.
        s.open(dir + "/avm1-unnamed-parent-hop-demo.swf");
        const auto parentHopRootValue = s.avm1GlobalProperty("_root");
        const auto parentHopRoot = std::get_if<nsr::AvmObjectPtr>(&parentHopRootValue);
        const auto parentHopRootFrame = parentHopRoot && *parentHopRoot
                                           ? (*parentHopRoot)->get("currentFrame")
                                           : nsr::AvmValue(std::monostate{});
        const auto parentHopOuter = parentHopRoot && *parentHopRoot
                                       ? (*parentHopRoot)->childAt(0)
                                       : nsr::AvmObjectPtr{};
        const auto parentHopOuterFrame = parentHopOuter
                                            ? parentHopOuter->get("currentFrame")
                                            : nsr::AvmValue(std::monostate{});
        const auto parentHopInner = parentHopOuter ? parentHopOuter->childAt(0)
                                                   : nsr::AvmObjectPtr{};
        const auto parentHopInnerFrame = parentHopInner
                                            ? parentHopInner->get("currentFrame")
                                            : nsr::AvmValue(std::monostate{});
        check(parentHopOuter && nsr::avmTruthy(parentHopOuter->get("playing")) &&
                  nsr::avmNumber(parentHopOuterFrame) == 2.,
                  ("AVM1 SetTarget ../ from a nested unnamed placement left its parent timeline at " +
                   std::to_string(nsr::avmNumber(parentHopOuterFrame))).c_str());
        check(std::get_if<double>(&parentHopRootFrame) &&
                  std::get<double>(parentHopRootFrame) == 1.,
                  ("AVM1 the unnamed-placement parent hop moved the stage root to " +
                   std::to_string(nsr::avmNumber(parentHopRootFrame))).c_str());
        check(parentHopInner && nsr::avmNumber(parentHopInnerFrame) == 1.,
                  ("AVM1 the unnamed-placement parent hop moved the executing timeline to " +
                   std::to_string(nsr::avmNumber(parentHopInnerFrame))).c_str());
        // An unnamed placement has to carry a handle its own timeline can be reached by, or a
        // `SetTarget` into that level has nothing to resolve: the reference assigns an
        // `instanceN` name from a player-wide counter to every unnamed display object
        // (`../RuffleTrace/core/src/display_object.rs:2818-2824`, `set_default_instance_name`)
        // and leo56's game container is reached that way (`_level0.instance3`), which is why
        // the reference seeks that container's playhead at load while our runtime had no name
        // for it at all. Adobe states only the authored-name half of the rule
        // (`docs/swf-spec-19.txt:927`, `:5574-5576`), so the handle is the compatibility
        // target; NSR numbers the movie-clip instances it binds in authored placement order,
        // so the root's own actions reach the first unnamed clip by that name and move it to
        // frame 2 while the second unnamed clip and the root stay on their authored frames.
        s.open(dir + "/avm1-unnamed-instance-handle-demo.swf");
        const auto handleRootValue = s.avm1GlobalProperty("_root");
        const auto handleRoot = std::get_if<nsr::AvmObjectPtr>(&handleRootValue);
        const auto handleFirstClip = handleRoot && *handleRoot
                                        ? (*handleRoot)->childAt(0)
                                        : nsr::AvmObjectPtr{};
        const auto handleSecondClip = handleRoot && *handleRoot
                                         ? (*handleRoot)->childAt(1)
                                         : nsr::AvmObjectPtr{};
        const auto handleFirstFrame = handleFirstClip ? handleFirstClip->get("currentFrame")
                                                     : nsr::AvmValue(std::monostate{});
        const auto handleSecondFrame = handleSecondClip ? handleSecondClip->get("currentFrame")
                                                       : nsr::AvmValue(std::monostate{});
        const auto handleRootFrame = handleRoot && *handleRoot
                                        ? (*handleRoot)->get("currentFrame")
                                        : nsr::AvmValue(std::monostate{});
        check(handleFirstClip && nsr::avmTruthy(handleFirstClip->get("playing")) &&
                  nsr::avmNumber(handleFirstFrame) == 2.,
                  ("AVM1 SetTarget instance1 left the unnamed placement at " +
                   std::to_string(nsr::avmNumber(handleFirstFrame))).c_str());
        check(handleSecondClip && nsr::avmNumber(handleSecondFrame) == 1.,
              ("AVM1 the unnamed instance handle seek also moved the second unnamed clip to " +
               std::to_string(nsr::avmNumber(handleSecondFrame))).c_str());
        check(std::get_if<double>(&handleRootFrame) &&
                  std::get<double>(handleRootFrame) == 1.,
              ("AVM1 SetTarget instance1 moved the root timeline to " +
               std::to_string(nsr::avmNumber(handleRootFrame))).c_str());
        // In AVM1, static graphics/text/morph/bitmap/video don't receive `instanceN` names,
        // while movie clips, buttons, and EditText do (EditText is tested above). Measured on
        // leo56 with an instrumented naming site: the named
        // ids are 0 (root), 10, 21, 234, 61, ... — the root's frame-1 shape and clip definition
        // consume NOTHING and the container (id 234) is `instance3`. So the unnamed shape placed
        // first stays NAMELESS (its debug path collapses onto the parent's, the reference worker's
        // `emit_clips` rule) and the unnamed sprite behind it answers `instance1`; the root's
        // `SetTarget "instance1"` seek moves ONLY the sprite to frame 2. The shape keeps its own
        // frame and still draws at 100,100 px; only the sprite moves.
        s.open(dir + "/avm1-unnamed-instance-numbering-demo.swf");
        const auto numberingRootValue = s.avm1GlobalProperty("_root");
        const auto numberingRoot = std::get_if<nsr::AvmObjectPtr>(&numberingRootValue);
        const auto numberingShape = numberingRoot && *numberingRoot
                                      ? (*numberingRoot)->childAt(0)
                                      : nsr::AvmObjectPtr{};
        const auto numberingSprite = numberingRoot && *numberingRoot
                                       ? (*numberingRoot)->childAt(1)
                                       : nsr::AvmObjectPtr{};
        const auto numberingShapeFrame = numberingShape
                                           ? numberingShape->get("currentFrame")
                                           : nsr::AvmValue(std::monostate{});
        const auto numberingSpriteFrame = numberingSprite
                                            ? numberingSprite->get("currentFrame")
                                            : nsr::AvmValue(std::monostate{});
        const auto numberingRootFrame = numberingRoot && *numberingRoot
                                          ? (*numberingRoot)->get("currentFrame")
                                          : nsr::AvmValue(std::monostate{});
        check(numberingShape && nsr::avmString(numberingShape->get("__timelineInstanceHandle"))
                  .isEmpty() &&
                  nsr::avmNumber(numberingShapeFrame) == 1.,
              ("AVM1 the unnamed shape placement took a handle or moved at " +
               std::to_string(nsr::avmNumber(numberingShapeFrame))).c_str());
        check(numberingSprite && nsr::avmString(numberingSprite->get("__timelineInstanceHandle"))
                  == QStringLiteral("instance1") &&
                  nsr::avmTruthy(numberingSprite->get("playing")) &&
                  nsr::avmNumber(numberingSpriteFrame) == 2.,
              ("AVM1 SetTarget instance1 left the unnamed sprite behind the unnamed shape at " +
               std::to_string(nsr::avmNumber(numberingSpriteFrame))).c_str());
        check(std::get_if<double>(&numberingRootFrame) &&
                  std::get<double>(numberingRootFrame) == 1.,
              ("AVM1 the unnamed-instance numbering seek moved the root timeline to " +
               std::to_string(nsr::avmNumber(numberingRootFrame))).c_str());
        // The seek lands on the sprite's playhead at load, but the tick-0 display list was built
        // from its frame-1 placements, so the frame-2 square is only visible from tick 1 on.
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235) &&
              s.movie->render(1, {650, 550}).pixelColor(210, 110) == QColor(240, 40, 40),
              "AVM1 the numbered shape still draws at 100,100 px and the seeked sprite shows its frame-2 square at 200,100 px");
        // The counter runs when an object is ADDED, not when its timeline placement is bound:
        // the reference names an unnamed display object in `on_add` (`set_default_instance_name`),
        // so leo56's container is `instance3` — the third object actually added — and an object
        // its timeline only places later has NO name at all until that frame. A bind-time walk
        // over the whole timeline numbered the same container `instance258`, which kept the two
        // engines' debug-state key sets disjoint (`shared-keys=0` in the duel). Here the late
        // sprite joins the list at frame 2, so right after open it carries no handle while the
        // frame-1 sprite already answers `instance1` and takes the root's seek to frame 2.
        s.open(dir + "/avm1-add-order-instance-naming-demo.swf");
        const auto addOrderRootValue = s.avm1GlobalProperty("_root");
        const auto addOrderRoot = std::get_if<nsr::AvmObjectPtr>(&addOrderRootValue);
        const auto addOrderEarly = addOrderRoot && *addOrderRoot
                                     ? (*addOrderRoot)->childAt(0)
                                     : nsr::AvmObjectPtr{};
        const auto addOrderLate = addOrderRoot && *addOrderRoot
                                    ? (*addOrderRoot)->childAt(1)
                                    : nsr::AvmObjectPtr{};
        check(addOrderEarly && nsr::avmString(addOrderEarly->get("__timelineInstanceHandle"))
                  == QStringLiteral("instance1") &&
                  nsr::avmTruthy(addOrderEarly->get("__timelinePlaced")),
              "AVM1 the frame-1 unnamed placement did not answer instance1 at open");
        check(addOrderLate && nsr::avmString(addOrderLate->get("__timelineInstanceHandle")).isEmpty() &&
                  !nsr::avmTruthy(addOrderLate->get("__timelinePlaced")),
              "AVM1 the late unnamed placement carried a bind-time handle before its placing frame");
        const auto addOrderEarlyFrame = addOrderEarly
                                          ? nsr::avmNumber(addOrderEarly->get("currentFrame"))
                                          : 0.;
        check(addOrderEarly && addOrderEarlyFrame == 2.,
              ("AVM1 SetTarget instance1 left the frame-1 unnamed placement at " +
               std::to_string(addOrderEarlyFrame)).c_str());
        s.advance(3. / (s.movie->swf.fps * s.speed));
        const auto lateHandle = addOrderLate
                                  ? nsr::avmString(addOrderLate->get("__timelineInstanceHandle"))
                                  : QString();
        // The nested shapes inside the frame-1 sprite consume NOTHING — AVM1 shapes stay
        // nameless (`graphic.rs:302` names only for AVM2 movies), so the late sprite is
        // `instance2`: 1 = the frame-1 sprite, 2 = the late sprite.
        check(addOrderLate && lateHandle == QStringLiteral("instance2") &&
                  nsr::avmTruthy(addOrderLate->get("__timelinePlaced")),
              ("AVM1 the late unnamed placement did not take instance2 when it joined the list handle=" +
               lateHandle.toStdString() + " placed=" +
               (addOrderLate && avmTruthy(addOrderLate->get("__timelinePlaced")) ? "1" : "0") +
               " children=" + std::to_string(addOrderRoot && *addOrderRoot
                                                ? (*addOrderRoot)->childCount() : 0u)).c_str());
        // A PlaceObject2 whose PlaceFlagHasClipDepth bit (0x40) is set defines a clip region
        // instead of joining the display list: the reference keeps it in the clip chain, so it
        // gets no `instanceN` handle, no debug scalars and no render slot, and it consumes no
        // number from the add-order counter. The fixture places the clip at depth 1 and an
        // unnamed sprite at depth 2, so the sprite answers `instance1` and is the root's only
        // child; a runtime that treated the clip as a child would name it `instance2`.
        s.open(dir + "/avm1-clipdepth-not-a-child-demo.swf");
        const auto clipDepthRootValue = s.avm1GlobalProperty("_root");
        const auto clipDepthRoot = std::get_if<nsr::AvmObjectPtr>(&clipDepthRootValue);
        const auto clipDepthChild = clipDepthRoot && *clipDepthRoot
                                      ? (*clipDepthRoot)->childAt(0)
                                      : nsr::AvmObjectPtr{};
        check(clipDepthRoot && *clipDepthRoot && (*clipDepthRoot)->childCount() == 1u &&
              clipDepthChild &&
              nsr::avmString(clipDepthChild->get("__timelineInstanceHandle"))
                  == QStringLiteral("instance1") &&
              nsr::avmTruthy(clipDepthChild->get("__timelinePlaced")),
              ("AVM1 the clipDepth placement joined the display list children=" +
               std::to_string(clipDepthRoot && *clipDepthRoot
                                  ? (*clipDepthRoot)->childCount() : 0u)).c_str());
        const auto clipDepthState = s.debugScalarState();
        check(clipDepthState.contains(QStringLiteral("avm1.clip._root.instance1.currentFrame")) &&
              !clipDepthState.contains(QStringLiteral("avm1.clip._root.instance2.x")),
              "AVM1 the clipDepth definition reported debug scalars of its own");
        s.open(dir + "/avm1-stopped-root-child-clock-demo.swf");
        s.setExecutionMetricsEnabled(true);
        const auto stoppedRootPlacementScansBefore =
            s.metrics.timelinePlacementEntriesScanned;
        const auto childFrameOne = s.renderFrame({650, 550});
        const auto stoppedRenderRevision = s.renderRevision;
        s.advance(3. / (s.movie->swf.fps * s.speed));
        const auto childFrameThree = s.renderFrame({650, 550});
        const auto stoppedRootPlacementScans =
            s.metrics.timelinePlacementEntriesScanned - stoppedRootPlacementScansBefore;
        check(stoppedRootPlacementScans <= 100,
              ("A stopped root's static siblings were repeatedly scanned while its one active child advanced: entries=" +
               std::to_string(stoppedRootPlacementScans)).c_str());
        const auto rootObjectValue = s.avm1GlobalProperty("_root");
        const auto rootObject = std::get_if<nsr::AvmObjectPtr>(&rootObjectValue);
        const auto rootCurrentFrame = rootObject && *rootObject
                                          ? (*rootObject)->get("currentFrame")
                                          : nsr::AvmValue(std::monostate{});
        const auto childTargetValue = s.avm1GlobalProperty("clipTarget");
        const auto childTarget = std::get_if<nsr::AvmObjectPtr>(&childTargetValue);
        const auto childCurrentFrame = childTarget && *childTarget
                                           ? (*childTarget)->get("currentFrame")
                                           : nsr::AvmValue(std::monostate{});
        const auto clipLocal = childTarget && *childTarget
                                   ? (*childTarget)->get("clipLocal")
                                   : nsr::AvmValue(std::monostate{});
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game &&
                  s.tick == 0 && std::get_if<double>(&rootCurrentFrame) &&
                  std::get<double>(rootCurrentFrame) == 1.,
              "A stopped AVM1 root advanced beyond its authored frame");
        check(std::get_if<double>(&childCurrentFrame) &&
                  std::get<double>(childCurrentFrame) == 2.,
              "A stopped AVM1 root froze a placed child playhead");
        check(std::get_if<double>(&clipLocal) && std::get<double>(clipLocal) == 42.,
              "AVM1 ClipAction did not store a new variable on its target MovieClip");
        check(childFrameOne.pixelColor(110, 110) == QColor(55, 201, 235) &&
                  childFrameThree.pixelColor(110, 110) == QColor(240, 40, 40),
              "A stopped AVM1 root did not render the advancing child clip frame");
        check(s.renderRevision > stoppedRenderRevision,
              "A stopped AVM1 root did not signal nested timeline redraws");
        s.enqueueInput({"key:RIGHT", 0, 0, true});
        s.advance(0);
        const auto keyTargetValue = s.avm1GlobalProperty("keyTarget");
        const auto keyTarget = std::get_if<nsr::AvmObjectPtr>(&keyTargetValue);
        check(childTarget && *childTarget && keyTarget && *keyTarget == *childTarget,
              "AVM1 key ClipAction did not execute with the placed clip as this");
        s.open(dir + "/avm1-goto-label-child-clock-demo.swf");
        const auto gotoLabelFrameOne = s.renderFrame({650, 550});
        const auto gotoLabelRenderRevision = s.renderRevision;
        s.advance(3. / (s.movie->swf.fps * s.speed));
        const auto gotoLabelFrameThree = s.renderFrame({650, 550});
        const auto gotoLabelRootValue = s.avm1GlobalProperty("_root");
        const auto gotoLabelRoot = std::get_if<nsr::AvmObjectPtr>(&gotoLabelRootValue);
        const auto gotoLabelRootFrame = gotoLabelRoot && *gotoLabelRoot
                                            ? (*gotoLabelRoot)->get("currentFrame")
                                            : nsr::AvmValue(std::monostate{});
        const auto gotoLabelChild = gotoLabelRoot && *gotoLabelRoot
                                        ? (*gotoLabelRoot)->childAt(0)
                                        : nsr::AvmObjectPtr{};
        const auto gotoLabelChildFrame = gotoLabelChild
                                             ? gotoLabelChild->get("currentFrame")
                                             : nsr::AvmValue(std::monostate{});
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game && s.tick == 0 &&
                  std::get_if<double>(&gotoLabelRootFrame) &&
                  std::get<double>(gotoLabelRootFrame) == 1.,
              "AVM1 GotoLabel did not stop the root at its labeled frame");
        check(std::get_if<double>(&gotoLabelChildFrame) &&
                  std::get<double>(gotoLabelChildFrame) == 2. &&
                  gotoLabelFrameOne.pixelColor(110, 110) == QColor(55, 201, 235) &&
                  gotoLabelFrameThree.pixelColor(110, 110) == QColor(240, 40, 40),
              "A stopped AVM1 root froze its child timeline after GotoLabel");
        check(s.renderRevision > gotoLabelRenderRevision,
              "A stopped AVM1 root did not signal child redraws after GotoLabel");
        s.open(dir + "/goto-frame2-root-label-demo.swf");
        const auto gotoFrame2RootLabelState = s.debugScalarState();
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game &&
                  s.tick == 2 &&
                  gotoFrame2RootLabelState.value(
                      QStringLiteral("avm1.clip._root.currentFrame")).toInt() == 3 &&
                  gotoFrame2RootLabelState.value(
                      QStringLiteral("avm1.clip._root.playing")).toBool() == false &&
                  nsr::avmNumber(s.avm1GlobalProperty("gotoFrame2LabelEntered")) == 42.,
              "Root ActionGotoFrame2 did not resolve and enter its string-labeled frame");
        s.open(dir + "/frame-script-demo.swf");
        check(s.playable && s.tick == 1 && s.paused,
              "Startup ActionGotoFrame did not stop at its selected frame");
        s.open(dir + "/avm1-get-time-demo.swf");
        const auto initialActionTime = nsr::avmNumber(s.avm1GlobalProperty("elapsed"));
        const auto getTimeBytes = s.movie->timeline.frameScripts.value(0).front();
        const auto getTimeRecords = nsr::Movie::decodeActionRecords(
            getTimeBytes, s.movie->swf.version);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const bool repeatedGetTimeSucceeded = s.executeActionRecords(getTimeRecords);
        const auto repeatedActionTime = nsr::avmNumber(s.avm1GlobalProperty("elapsed"));
        check(s.playable && std::isfinite(initialActionTime) && initialActionTime >= 0. &&
                  repeatedGetTimeSucceeded && repeatedActionTime > initialActionTime,
              "AVM1 GetTime did not push advancing monotonic milliseconds");
        QTemporaryDir getTimeStateDir;
        s.pause(nsr::PauseReason::Runner);
        const auto getTimeStatePath = getTimeStateDir.filePath("get-time-state.json");
        s.save(getTimeStatePath);
        nsr::AvmSession restoredGetTime;
        restoredGetTime.restore(getTimeStatePath);
        const bool restoredGetTimeSucceeded =
            restoredGetTime.executeActionRecords(getTimeRecords);
        check(getTimeStateDir.isValid() && restoredGetTimeSucceeded &&
                  nsr::avmNumber(restoredGetTime.avm1GlobalProperty("elapsed")) >=
                      repeatedActionTime,
              "AVM1 GetTime moved backward after restoring a save state");
        s.open(dir + "/avm1-clone-playhead-swf4-demo.swf");
        const auto clonePlayheadRootValue = s.avm1GlobalProperty("_root");
        const auto clonePlayheadRoot =
            std::get_if<nsr::AvmObjectPtr>(&clonePlayheadRootValue);
        const auto clonePlayheadValue = clonePlayheadRoot && *clonePlayheadRoot
                                            ? (*clonePlayheadRoot)->get("clone")
                                            : nsr::AvmValue(std::monostate{});
        const auto clonePlayhead = std::get_if<nsr::AvmObjectPtr>(&clonePlayheadValue);
        check(s.playable && clonePlayhead && *clonePlayhead &&
                  nsr::avmNumber((*clonePlayhead)->get("currentFrame")) == 1. &&
                  nsr::avmTruthy((*clonePlayhead)->get("playing")),
              "SWF4 CloneSprite did not create a playing frame-1 instance");
        const auto cloneTransformState = s.debugScalarState();
        check(cloneTransformState.value(
                  "avm1.clip._root.source#1.alphaAdd").toDouble(-1000.) == -64. &&
                  cloneTransformState.value(
                  "avm1.clip._root.clone#2.alphaAdd").toDouble(-1000.) == -64.,
              "SWF4 CloneSprite did not preserve its source additive alpha transform");
        s.advance(1. / (s.movie->swf.fps * s.speed));
        const auto cloneFrameAfterAdvance =
            nsr::avmNumber((*clonePlayhead)->get("currentFrame"));
        const auto cloneFrameFailure =
            ("SWF4 CloneSprite instance did not advance its independent playhead; frame=" +
             std::to_string(cloneFrameAfterAdvance));
        check(cloneFrameAfterAdvance == 2., cloneFrameFailure.c_str());
        s.advance(1. / (s.movie->swf.fps * s.speed));
        check(nsr::avmNumber((*clonePlayhead)->get("currentFrame")) == 1. &&
                  std::holds_alternative<std::monostate>((*clonePlayheadRoot)->get("clone")),
              "SWF4 RemoveSprite did not remove the clone at its authored depth");
        s.open(dir + "/avm1-clone-nested-clock-swf4-demo.swf");
        s.advance(frameSecondsAt30Fps);
        const auto cloneClockRootValue = s.avm1GlobalProperty("_root");
        const auto cloneClockRoot = std::get_if<nsr::AvmObjectPtr>(&cloneClockRootValue);
        const auto cloneClockValue = cloneClockRoot && *cloneClockRoot
                                         ? (*cloneClockRoot)->get("clone")
                                         : nsr::AvmValue(std::monostate{});
        const auto cloneClock = std::get_if<nsr::AvmObjectPtr>(&cloneClockValue);
        const auto cloneClockNested = cloneClock && *cloneClock
                                          ? (*cloneClock)->childAt(0)
                                          : nsr::AvmObjectPtr{};
        const auto countPlacedCloneClockChildren = [&cloneClockNested]() {
            size_t count = 0;
            if (!cloneClockNested)
                return count;
            for (size_t index = 0; index < cloneClockNested->childCount(); ++index) {
                const auto child = cloneClockNested->childAt(index);
                if (child && nsr::avmTruthy(child->get("__timelinePlaced")))
                    ++count;
            }
            return count;
        };
        const auto cloneClockFrameOneChildren = countPlacedCloneClockChildren();
        check(cloneClockNested && cloneClockFrameOneChildren == 1,
              ("SWF4 CloneSprite did not bind the nested timeline's initial child; children=" +
               std::to_string(cloneClockFrameOneChildren)).c_str());
        s.advance(frameSecondsAt30Fps);
        const auto cloneClockFrameTwoChildren = countPlacedCloneClockChildren();
        check(cloneClockNested && cloneClockFrameTwoChildren == 2,
              ("SWF4 CloneSprite did not update nested timeline placements on frame 2; children=" +
               std::to_string(cloneClockFrameTwoChildren)).c_str());
        s.advance(frameSecondsAt30Fps);
        const auto cloneClockFrameThreeChildren = countPlacedCloneClockChildren();
        check(cloneClockNested && cloneClockFrameThreeChildren == 2,
              ("SWF4 CloneSprite did not replace nested timeline placements on frame 3; children=" +
               std::to_string(cloneClockFrameThreeChildren)).c_str());
        s.open(dir + "/avm1-clone-parent-goto-child-clock-swf4-demo.swf");
        s.advance(frameSecondsAt30Fps);
        const auto cloneNavRootValue = s.avm1GlobalProperty("_root");
        const auto cloneNavRoot = std::get_if<nsr::AvmObjectPtr>(&cloneNavRootValue);
        const auto cloneNavCloneValue = cloneNavRoot && *cloneNavRoot
                                            ? (*cloneNavRoot)->get("clone")
                                            : nsr::AvmValue(std::monostate{});
        const auto cloneNavClone = std::get_if<nsr::AvmObjectPtr>(&cloneNavCloneValue);
        const auto cloneNavNested = cloneNavClone && *cloneNavClone
                                        ? (*cloneNavClone)->childAt(0)
                                        : nsr::AvmObjectPtr{};
        const auto cloneNavFrame = [&cloneNavNested]() {
            return cloneNavNested
                       ? nsr::avmNumber(cloneNavNested->get("currentFrame"))
                       : 0.;
        };
        const auto cloneNavEntries = [&cloneNavNested]() {
            return cloneNavNested
                       ? nsr::avmNumber(cloneNavNested->get("__avm1ClipFrameEntries"))
                       : 0.;
        };
        check(cloneNavNested && cloneNavFrame() == 1. && cloneNavEntries() == 1.,
              "SWF4 CloneSprite repeated-goto fixture did not enter nested frame 1");
        s.advance(frameSecondsAt30Fps);
        check(cloneNavFrame() == 2. && cloneNavEntries() == 2.,
              ("SWF4 CloneSprite parent goto suppressed a nested frame entry; frame=" +
               std::to_string(cloneNavFrame()) + " entries=" +
               std::to_string(cloneNavEntries())).c_str());
        s.advance(frameSecondsAt30Fps);
        check(cloneNavFrame() == 3. && cloneNavEntries() == 3.,
              ("SWF4 CloneSprite parent goto left the nested clip behind; frame=" +
               std::to_string(cloneNavFrame()) + " entries=" +
               std::to_string(cloneNavEntries())).c_str());
        s.open(dir + "/loaded-clone-parent-goto-child-clock-demo.swf");
        s.resume();
        s.advance(frameSecondsAt30Fps);
        s.advance(frameSecondsAt30Fps);
        s.advance(frameSecondsAt30Fps);
        const auto loadedCloneNavState = s.debugScalarState();
        check(loadedCloneNavState.value(
                  "avm1.clip._level3.clone.nested.currentFrame").toDouble(-1.) == 4. &&
                  loadedCloneNavState.value(
                  "avm1.clip._level3.clone.nested.childCount").toDouble(-1.) == 8. &&
                  loadedCloneNavState.value(
                  "avm1.clip._level3.clone.nested.childAt0").toDouble(-1.) == 222.,
              ("Loaded-level CloneSprite did not enter the cloned nested clip's frame 4 display list; frame=" +
               std::to_string(loadedCloneNavState.value(
                   "avm1.clip._level3.clone.nested.currentFrame").toDouble(-1.)) +
               " entries=" + std::to_string(loadedCloneNavState.value(
                   "avm1.clip._level3.clone.nested.frameEntries").toDouble(-1.)) +
               " level=" + std::to_string(loadedCloneNavState.value(
                   "avm1.clip._level3.currentFrame").toDouble(-1.)) +
               " clone=" + std::to_string(loadedCloneNavState.value(
                   "avm1.clip._level3.clone.currentFrame").toDouble(-1.))).c_str());
        s.advance(frameSecondsAt30Fps);
        const auto loadedCloneNavNextState = s.debugScalarState();
        check(loadedCloneNavNextState.value(
                  "avm1.clip._level3.clone.nested.currentFrame").toDouble(-1.) == 4. &&
                  loadedCloneNavNextState.value(
                  "avm1.clip._level3.clone.nested.childCount").toDouble(-1.) == 8.,
              "Loaded-level CloneSprite parent goto suppressed its nested frame entry");
        s.open(dir + "/avm1-clone-depth-replacement-swf4-demo.swf");
        const auto cloneDepthRootValue = s.avm1GlobalProperty("_root");
        const auto cloneDepthRoot = std::get_if<nsr::AvmObjectPtr>(&cloneDepthRootValue);
        const auto firstCloneValue = cloneDepthRoot && *cloneDepthRoot
                                         ? (*cloneDepthRoot)->get("firstClone")
                                         : nsr::AvmValue(std::monostate{});
        const auto replacementCloneValue = cloneDepthRoot && *cloneDepthRoot
                                               ? (*cloneDepthRoot)->get("replacementClone")
                                               : nsr::AvmValue(std::monostate{});
        const auto replacementClone = std::get_if<nsr::AvmObjectPtr>(&replacementCloneValue);
        check(cloneDepthRoot && *cloneDepthRoot,
              "SWF4 CloneSprite depth fixture did not expose _root");
        QStringList cloneActionOpcodes;
        if (!s.movie->timeline.frameScripts.value(0).isEmpty()) {
            const auto records = nsr::Movie::decodeActionRecords(
                s.movie->timeline.frameScripts.value(0).front(), s.movie->swf.version);
            for (const auto &record : records)
                cloneActionOpcodes << QString::number(record.opcode, 16);
        }
        check(std::holds_alternative<std::monostate>(firstCloneValue),
              ("SWF4 CloneSprite left the replaced instance name attached to _root; action opcodes=" +
               cloneActionOpcodes.join(',')).toStdString().c_str());
        QStringList cloneDepthChildren;
        if (cloneDepthRoot && *cloneDepthRoot) {
            for (size_t index = 0; index < (*cloneDepthRoot)->childCount(); ++index) {
                const auto child = (*cloneDepthRoot)->childAt(index);
                if (child)
                    cloneDepthChildren << avmString(child->get("name")) + QLatin1Char('@') +
                                              QString::number(avmNumber(child->get("__timelineDepth")));
            }
        }
        check(replacementClone && *replacementClone,
              ("SWF4 CloneSprite did not create the replacement instance; root properties=" +
               (cloneDepthRoot && *cloneDepthRoot
                    ? (*cloneDepthRoot)->propertyNames().join(',') : QStringLiteral("<no-root>")) +
               " children=" + cloneDepthChildren.join(',')).toStdString().c_str());
        const auto replacementFrame = replacementClone && *replacementClone
                                          ? nsr::avmNumber((*replacementClone)->get("currentFrame"))
                                          : -1.;
        check(replacementFrame == 1.,
              ("SWF4 CloneSprite replacement did not start at frame 1; frame=" +
               std::to_string(replacementFrame)).c_str());
        check(cloneDepthRoot && *cloneDepthRoot && (*cloneDepthRoot)->childCount() == 2,
              ("SWF4 CloneSprite kept multiple runtime children at one depth; children=" +
               std::to_string(cloneDepthRoot && *cloneDepthRoot
                                  ? (*cloneDepthRoot)->childCount() : 0)).c_str());
        const auto cloneTestSpeed = s.speed;
        s.speed = 1.;
        {
            nsr::AvmSession field;
            field.open(dir + "/avm1-clone-parent-position-swf4-demo.swf");
            field.resolution = {650, 550};
            field.resume();
            const auto scene = field.renderFrame(field.resolution);
            const auto state = field.debugScalarState();
            check(nsr::avmNumber(field.avm1GlobalProperty("parentX")) == 100. &&
                      nsr::avmNumber(field.avm1GlobalProperty("parentY")) == 120. &&
                      nsr::avmNumber(field.avm1GlobalProperty("scriptX")) == 360. &&
                      nsr::avmNumber(field.avm1GlobalProperty("scriptY")) == 300.,
                  "Plain x and y variables changed the parent MovieClip transform");
            check(scene.pixelColor(145, 185) == QColor(55, 201, 235) &&
                      scene.pixelColor(165, 205) == QColor(24, 34, 52) &&
                      scene.pixelColor(405, 365) == QColor(24, 34, 52) &&
                      state.value("avm1.clip._root.field.copy.x").toDouble() == 140. &&
                      state.value("avm1.clip._root.field.copy.y").toDouble() == 180. &&
                      state.value("avm1.clip._root.field.childDepthAt1").toInt() == 16384,
                  "A nested clone lost its parent transform, half scale or live depth");
            field.enqueueInput({"mousemove", 145, 185, false});
            field.enqueueInput({"mouse", 145, 185, true});
            field.advance(0.);
            check(nsr::avmNumber(field.avm1GlobalProperty("hit")) == 40.,
                  "A cloned button did not run in the duplicate's scope");
            field.enqueueInput({"mouse", 145, 185, false});
            field.advanceFrames(1);
            const auto moved = field.renderFrame(field.resolution);
            check(nsr::avmNumber(field.avm1GlobalProperty("scriptX")) == 360. &&
                      moved.pixelColor(145, 185) == QColor(24, 34, 52) &&
                      moved.pixelColor(245, 185) == QColor(55, 201, 235),
                  "Moving the parent overwrote its x variable or left the clone behind");
        }
        s.open(dir + "/avm1-scaled-parent-metrics-swf4-demo.swf");
        check(nsr::avmNumber(s.avm1GlobalProperty("childWidth")) == 40. &&
                  nsr::avmNumber(s.avm1GlobalProperty("childHeight")) == 40. &&
                  nsr::avmNumber(s.avm1GlobalProperty("sx")) == 100. &&
                  nsr::avmNumber(s.avm1GlobalProperty("sy")) == 100. &&
                  nsr::avmNumber(s.avm1GlobalProperty("copyStart")) == 20. &&
                  nsr::avmNumber(s.avm1GlobalProperty("copyScale")) == 100. &&
                  nsr::avmNumber(s.avm1GlobalProperty("copyX")) == -40.9 &&
                  nsr::avmNumber(s.avm1GlobalProperty("copyY")) == 43.5,
              "A child inherited stage scale or a clone failed to truncate fractional twips");
        s.open(dir + "/avm1-clone-offscreen-body-swf4-demo.swf");
        // Ruffle's worker leaves the startup frame red; each player tick
        // alternates the duplicated segment to gold and back to red.
        s.advance(frameSecondsAt30Fps);
        const auto offscreenBodyFirstWalkFrame = s.renderFrame({650, 550});
        check(offscreenBodyFirstWalkFrame.pixelColor(130, 175) == QColor(153, 120, 0) &&
                  offscreenBodyFirstWalkFrame.pixelColor(230, 175) == QColor(153, 120, 0),
              "SWF4 CloneSprite first walk frame did not match the reference");
        s.advance(frameSecondsAt30Fps);
        const auto offscreenBodyFrame = s.renderFrame({650, 550});
        check(offscreenBodyFrame.pixelColor(130, 175) == QColor(153, 0, 0) &&
                  offscreenBodyFrame.pixelColor(230, 175) == QColor(153, 0, 0),
              ("SWF4 CloneSprite duplicates did not paint with the template's tinted color transform: " +
               offscreenBodyFrame.pixelColor(130, 175).name().toStdString() + "," +
               offscreenBodyFrame.pixelColor(230, 175).name().toStdString() + " tick=" +
               std::to_string(s.tick) + " seq=" + std::to_string(s.simulationFrameSequence)).c_str());
        check(offscreenBodyFrame.pixelColor(170, 175) == QColor(0, 0, 0) &&
                  offscreenBodyFrame.pixelColor(130, 300) == QColor(0, 0, 0),
              "SWF4 CloneSprite painted the parked template or oversized its duplicates");
        s.advance(frameSecondsAt30Fps);
        const auto offscreenBodySecondWalkFrame = s.renderFrame({650, 550});
        check(offscreenBodySecondWalkFrame.pixelColor(130, 175) == QColor(153, 120, 0) &&
                  offscreenBodySecondWalkFrame.pixelColor(230, 175) == QColor(153, 120, 0),
              "SWF4 CloneSprite recreated duplicates did not restart on the reference frame");
        s.advance(frameSecondsAt30Fps);
        const auto offscreenBodyThirdWalkFrame = s.renderFrame({650, 550});
        check(offscreenBodyThirdWalkFrame.pixelColor(130, 175) == QColor(153, 0, 0) &&
                  offscreenBodyThirdWalkFrame.pixelColor(230, 175) == QColor(153, 0, 0),
              "SWF4 CloneSprite duplicate walk did not match the reference after recreation");
        s.speed = cloneTestSpeed;
        uint32_t steppedRngState = 123456u;
        for (int draw = 0; draw < 10003; ++draw)
            steppedRngState = nsr::avm1RandomLfsrStep(steppedRngState);
        check(nsr::avm1RandomAdvance(123456u, 10003) == steppedRngState,
              "AVM1 RNG seed/draw cursor fast-forward did not match repeated draws");
        s.open(dir + "/avm1-random-number-demo.swf");
        const auto firstRandomNumber = nsr::avmNumber(s.avm1GlobalProperty("roll"));
        const auto randomBytes = s.movie->timeline.frameScripts.value(0).front();
        const auto randomRecords = nsr::Movie::decodeActionRecords(
            randomBytes, s.movie->swf.version);
        QTemporaryDir randomStateDir;
        s.pause(nsr::PauseReason::Runner);
        const auto randomStatePath = randomStateDir.filePath("random-state.json");
        s.save(randomStatePath);
        QFile randomStateFile(randomStatePath);
        const bool randomStateOpened = randomStateFile.open(QIODevice::ReadOnly);
        const auto randomStateJson = randomStateOpened
                                         ? QJsonDocument::fromJson(randomStateFile.readAll()).object()
                                         : QJsonObject{};
        const auto savedRandomSeed = randomStateJson.value("avm1RandomSeed").toString().toULongLong();
        const auto savedRandomDrawCount =
            randomStateJson.value("avm1RandomDrawCount").toString().toULongLong();
        check(randomStateOpened && randomStateJson.value("version").toInt() == 2 &&
                  !randomStateJson.value("avm1RandomSeed").toString().isEmpty() &&
                  !randomStateJson.value("avm1RandomDrawCount").toString().isEmpty() &&
                  !randomStateJson.contains("avm1RandomState"),
              "Native save state did not encode the portable AVM1 RNG seed/draw cursor");
        const bool nextRandomSucceeded = s.executeActionRecords(randomRecords);
        const auto expectedNextRandom = nsr::avmNumber(s.avm1GlobalProperty("roll"));
        nsr::AvmSession restoredRandom;
        restoredRandom.restore(randomStatePath);
        const auto restoredRngState = restoredRandom.debugScalarState();
        const bool restoredRandomSucceeded =
            restoredRandom.executeActionRecords(randomRecords);
        const auto restoredNextRandom =
            nsr::avmNumber(restoredRandom.avm1GlobalProperty("roll"));
        const auto randomResultDescription =
            "AVM1 RandomNumber failed (first=" + std::to_string(firstRandomNumber) +
            ", next=" + std::to_string(expectedNextRandom) +
            ", restored=" + std::to_string(restoredNextRandom) +
            ", nextOK=" + std::to_string(nextRandomSucceeded) +
            ", restoredOK=" + std::to_string(restoredRandomSucceeded) +
            ", playable=" + std::to_string(s.playable) + ")";
        check(s.playable && randomStateDir.isValid() &&
                  firstRandomNumber >= 0. && firstRandomNumber < 10. &&
                  std::trunc(firstRandomNumber) == firstRandomNumber &&
                  nextRandomSucceeded && restoredRandomSucceeded &&
                  uint64_t(restoredRngState.value("avm1.player.rng_seed").toDouble(-1.)) ==
                      savedRandomSeed &&
                  uint64_t(restoredRngState.value("avm1.player.rng_draw_count").toDouble(-1.)) ==
                      savedRandomDrawCount &&
                  restoredNextRandom == expectedNextRandom,
              randomResultDescription.c_str());
        s.open(dir + "/init-action-demo.swf");
        check(s.playable && s.movie->initActions.contains(3) && s.paused &&
                  s.pauseReason == nsr::PauseReason::Game &&
                  !s.movie->warnings.join(" ").contains("Button scripts"),
              "DoInitAction startup behavior was not executed or was misclassified");
        const auto activationCopy = nsr::Movie::decodeActionRecords(
            QByteArray::fromHex("96060000434f505900960b0000414354495641544544001c1d00"), 6);
        check(s.executeActionRecords(activationCopy) &&
                  std::holds_alternative<bool>(s.avm1GlobalProperty("COPY")) &&
                  std::get<bool>(s.avm1GlobalProperty("COPY")),
              "AVM1 ACTIVATED global was not readable through GetVariable/SetVariable");
        s.open(dir + "/empty-timeline-demo.swf");
        check(s.playable && s.movie->shapes.empty(), "Empty timeline demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(10, 10) == QColor(12, 34, 56),
              "Empty timeline background was not rendered");
        // The reference logs the failed PlaceObject tag and keeps loading
        // (tag_utils.rs:86-90), so the truncated placement degrades to a warning.
        bool badPlacementLoaded = false;
        try {
            s.open(dir + "/bad-placement-demo.swf");
            badPlacementLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(badPlacementLoaded, "Truncated placement demo was rejected instead of degraded like the reference");
        s.open(dir + "/morph-ratio-on-shape-swf3-demo.swf");
        check(s.playable && s.capabilityState() == "interactive" &&
                  s.movie->frameScriptsAt(0).isEmpty() && !s.movie->frameScripts.isEmpty() &&
                  s.movie->warnings.contains(
                      QStringLiteral("Morph-shape placement references an undecoded morph asset")) &&
                  !s.movie->render(0, {320, 240}).isNull(),
              "Recoverable SWF3 warning or later first frame script incorrectly disabled playback");
        s.open(dir + "/morph-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Morph-shape interpolation"),
              "Morph demo was not classified as unsupported");
        s.open(dir + "/morph-interpolate-demo.swf");
        check(!s.movie->morphEdges.value(14).first.isEmpty() &&
                  s.movie->morphEdges.value(14).first.size() ==
                      s.movie->morphEdges.value(14).second.size() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Morph edge pairs were not decoded");
        // The reference lerps each morph control point in f32 and rounds to whole
        // twips before placement (`morph_shape.rs:419 lerp_twips`, weights a=1-b,
        // b=ratio u16/65535). At ratio 16384 the x edges 4->35 and 8->39 land at
        // 12 and 16 twips; at 20x placement an unrounded 11.75/15.75 leaves the
        // probe pixels (236,40) and (316,120) outside the fill, so these pins
        // fail until the interpolation rounds to twips like the reference.
        s.open(dir + "/morph-twips-ratio-rounding-demo.swf");
        const auto twipsRoundFrame = s.movie->render(0, {650, 550});
        const auto twipsStepProbe = twipsRoundFrame.pixelColor(316, 120);
        check(s.movie->morphEdges.value(40).first.size() >= 11 &&
                  s.movie->morphEdges.value(40).first.size() ==
                      s.movie->morphEdges.value(40).second.size() &&
                  twipsRoundFrame.pixelColor(236, 40).red() > 150 &&
                  twipsRoundFrame.pixelColor(236, 40).green() < 100 &&
                  twipsStepProbe.red() > 150 && twipsStepProbe.green() < 100,
              "Morph control points were not interpolated with the reference f32 lerp rounded to whole twips");
        // The same morphs in SnakeMania's own grammar and version: tag 46 `DefineMorphShape`
        // (SHAPE version 1) inside a SWFv4 movie, which the reference reads through
        // `read.rs:467 Tag::DefineMorphShape -> read.rs:1233 read_define_morph_shape(1)`:
        // two bounds RECTs then Offset, with NO edge-bound RECTs and NO flags byte (those are
        // gated on shape version >= 2), while `read.rs:1389 read_morph_fill_style` still reads
        // RGBA pairs and `read.rs:1326 read_morph_line_style` reads a v1 record four bytes
        // shorter than MorphLineStyle2. The tag-84 fixtures above would pass without this
        // v1 path, so each game-grammar twin is pinned on its own.
        s.open(dir + "/morph-twips-ratio-rounding-swf4-demo.swf");
        const auto swf4TwipsFrame = s.movie->render(0, {650, 550});
        const auto swf4TwipsStep = swf4TwipsFrame.pixelColor(316, 120);
        check(s.movie->morphEdges.value(40).first.size() >= 11 &&
                  s.movie->morphEdges.value(40).first.size() ==
                      s.movie->morphEdges.value(40).second.size() &&
                  swf4TwipsFrame.pixelColor(236, 40).red() > 150 &&
                  swf4TwipsFrame.pixelColor(236, 40).green() < 100 &&
                  swf4TwipsStep.red() > 150 && swf4TwipsStep.green() < 100,
              "The SWFv4 tag-46 (shape version 1) morph grammar was not decoded and interpolated to whole twips");
        s.open(dir + "/morph2-alpha-swf4-demo.swf");
        const auto swf4AlphaFrame = s.movie->render(0, {650, 550});
        check(s.movie->morphFillPalettes.value(27).first.value(0).alpha() == 0 &&
                  s.movie->morphFillPalettes.value(27).second.value(0).alpha() == 56 &&
                  swf4AlphaFrame.pixelColor(325, 275) == QColor(34, 43, 52),
              "The SWFv4 tag-46 morph did not lerp its RGBA fill pair with the reference u8 truncating cast");
        s.open(dir + "/morph2-line-style-swf4-demo.swf");
        const auto swf4LineFrame = s.movie->render(0, {650, 550});
        check(s.movie->morphLineStyles.value(28).startColor == QColor(255, 0, 0, 255) &&
                  // The reference strokes nothing here: `swBackendRenderer` draws one
                  // fill command (`types=C colors=229, 229, 229,28 tris=2`) because the
                  // morph edge stream never selects a line style, so a renderer that
                  // strokes every morph line style in the table lands (55, 63, 71).
                  swf4LineFrame.pixelColor(325, 275) == QColor(34, 43, 52),
              "The SWFv4 tag-46 morph line-style record was misdecoded, or its unselected "
              "line style was painted where the reference paints only the fill");
        s.open(dir + "/morph-eye-hairline-swf4-demo.swf");
        const auto eyeHairlineFrame = s.movie->render(0, {650, 550});
        check(s.movie->morphLineStyles.value(5).startColor == QColor(255, 255, 255, 255) &&
                  // SnakeMania draws its snake's eye as morph id=5: tag 46 DefineMorphShape in a
                  // SWFv4 movie with an EMPTY fill table (`dumpshape: fills=0`) and one 1-twip
                  // white line style; the StartEdges StyleChange SELECTS the line only
                  // (`fill0=None line=Some(1)`), so the ONLY paint is the lerped contour stroked
                  // at one DEVICE pixel (`tessellator.rs:352 width.max(1.0/scale)`) tinted by the
                  // placement's multiply color transform (153,0,0): the 1-twip white line lerps to
                  // white, truncates through `morph_shape.rs:408 lerp_color`, and 255*153/256
                  // floors to 152. The ring spans x=299..420, y=199..260 device pixels.
                  eyeHairlineFrame.pixelColor(360, 199) == QColor(152, 0, 0) &&
                  eyeHairlineFrame.pixelColor(299, 230) == QColor(152, 0, 0) &&
                  eyeHairlineFrame.pixelColor(420, 230) == QColor(152, 0, 0) &&
                  eyeHairlineFrame.pixelColor(360, 260) == QColor(152, 0, 0) &&
                  eyeHairlineFrame.pixelColor(360, 230) == QColor(255, 255, 255),
              "The line-selecting tag-46 morph edge stream was not stroked as the reference "
              "strokes its 1-twip tinted hairline contour");
        s.open(dir + "/morph-gradient-fill-swf4-demo.swf");
        const auto swf4GradientFrame = s.movie->render(0, {650, 550});
        check(s.movie->morphFillPalettes.value(45).first.size() == 1 &&
                  // A morph gradient is lerped as a whole style at the placement ratio,
                  // never approximated by one stop: `morph_shape.rs:615 lerp_gradient`
                  // lerps the two matrices with `lerp_matrix` (`morph_shape.rs:591`,
                  // Fixed16 elementwise plus `lerp_twips` translation) and every stop
                  // ratio and channel with the same truncating u8 cast as `lerp_color`
                  // (`morph_shape.rs:408`). The fixture's stops sit at ratios 128/129 so
                  // each half of the shape is a flat field of one lerped stop color: at
                  // ratio u16 8192 (f32 b=0.12500191) stop 0 goes (255,0,0,255)+(0,0,255,255)
                  // -> (223,0,31) and stop 1 goes (0,255,0,255)+(255,0,255,255) ->
                  // (31,223,31); the reference's own `swbackend.shape` trace paints exactly
                  // those two fields, split at the shape's x = 250 device column.
                  swf4GradientFrame.pixelColor(200, 250) == QColor(223, 0, 31) &&
                  swf4GradientFrame.pixelColor(300, 250) == QColor(31, 223, 31) &&
                  !swf4GradientFrame.isNull(),
              "A tag-46 morph gradient fill style was discarded instead of lerped and painted "
              "as a gradient, so the shape is one flat field of the first stop color");
        s.open(dir + "/morph-color-transform-swf3-demo.swf");
        const auto tintedMorphFrame = s.renderFrame({650, 550});
        check(s.playable && !s.movie->morphPaths.value(28).isEmpty() &&
                  tintedMorphFrame.pixelColor(100, 250) == QColor(0, 0, 0) &&
                  tintedMorphFrame.pixelColor(250, 250) == QColor(153, 0, 0) &&
                  tintedMorphFrame.pixelColor(400, 225) == QColor(153, 0, 0) &&
                  tintedMorphFrame.pixelColor(400, 262) == QColor(153, 0, 0) &&
                  tintedMorphFrame.pixelColor(385, 266) == QColor(153, 0, 0) &&
                  tintedMorphFrame.pixelColor(375, 267) == QColor(153, 0, 0) &&
                  // The reference paints NO outline stroke for these morph segments: its own
                  // rasterizer trace (`[swbackend.shape] id=1 draws=1 tris=31 types=C`) lists
                  // only fill commands and never `L`, because the authored edge stream selects
                  // fill style 1 only (`dumpshape`: morph id=28 `fills=1 records=5 newStyles=1`,
                  // one zero-width line style in the TABLE). The mid-ratio placement's fill
                  // spans x=359..439 and y=224..264 device pixels, so the columns just outside
                  // it stay background; a renderer that strokes every morph line style in the
                  // table paints (153,0,0) there instead.
                  tintedMorphFrame.pixelColor(356, 247) == QColor(255, 255, 255) &&
                  tintedMorphFrame.pixelColor(443, 247) == QColor(255, 255, 255),
              "The tinted morph placement did not paint with the placement color transform, "
              "the mid-ratio placement collapsed its unstyled EndEdges contour against the "
              "reversed StartEdges fill0 contour, or a morph line style the edge stream never "
              "selected was painted as an outline stroke the reference does not draw");
        check(s.movie->morphEdges.value(28).first.size() ==
                  s.movie->morphEdges.value(28).second.size() &&
                  s.movie->morphEdges.value(28).first.size() >= 40,
              "The verbatim morph streams were recovered or flattened too coarsely instead of decoding with their EndShapeRecord terminator and span-scaled curves");
        s.open(dir + "/morph-line-to-fill-demo.swf");
        const auto lineToFillPaths = s.movie->morphPaths.value(31);
        const auto lineToFillFrame = s.movie->render(0, {650, 550});
        check(s.playable && lineToFillPaths.size() == 1 &&
                  lineToFillPaths.front().startStrokeOnly &&
                  !lineToFillPaths.front().endStrokeOnly &&
                  lineToFillPaths.front().start.size() ==
                      lineToFillPaths.front().end.size() &&
                  lineToFillFrame.pixelColor(100, 145).blue() > 180 &&
                  lineToFillFrame.pixelColor(120, 145).green() > 240 &&
                  lineToFillFrame.pixelColor(270, 145).green() > 180 &&
                  lineToFillFrame.pixelColor(270, 145).red() > 40 &&
                  lineToFillFrame.pixelColor(270, 145).red() < 230 &&
                  lineToFillFrame.pixelColor(420, 145).green() > 150 &&
                  lineToFillFrame.pixelColor(420, 145).red() < 30 &&
                  lineToFillFrame.pixelColor(570, 145).green() > 240,
              "Morph contour ratios were not kept per placement, or line-to-fill rendering failed");
        // The reference floors a stroked path at one DEVICE pixel at the placement's
        // world scale (render/src/tessellator.rs width.max(1.0/scale) with the scale the
        // core reads off the world matrix, core/src/display_object/graphic.rs current_scale
        // = ((|a+c|^2 + |b+d|^2)/2)^.5). So a one-twip line style still paints a one-pixel
        // band hugging the contour: the fill of each 40px square reaches x15..54 at 1x
        // (A), x150..229 at 2x (B) and x300..619 at 8x (C), and the floored stroke adds
        // exactly one device pixel on the right (55, 230, 620) and never the extra shape
        // pixels a shape-space floor would add at 8x (x299 stays background).
        s.open(dir + "/stroke-hairline-demo.swf");
        const auto hairlineFrame = s.movie->render(0, {650, 550});
        check(s.playable &&
                  hairlineFrame.pixelColor(55, 50) == QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(56, 50) != QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(14, 50) != QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(230, 70) == QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(231, 70) != QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(149, 70) != QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(620, 180) == QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(621, 180) != QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(299, 180) != QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(632, 70) == QColor(20, 60, 255) &&
                  hairlineFrame.pixelColor(633, 70) != QColor(20, 60, 255),
              "A sub-pixel DefineShape line style was not floored to one pixel by the "
              "shape's own stroke color, so the floored hairline band is missing at some "
              "placement scale");
        s.open(dir + "/morph2-alpha-demo.swf");
        const auto morph2Frame = s.movie->render(0, {650, 550});
        const auto morph2Pixel = morph2Frame.pixelColor(325, 275);
        check(s.movie->morphEdges.value(27).first.size() >= 3 &&
                  s.movie->morphFillPalettes.value(27).first.value(0).alpha() == 0 &&
                  s.movie->morphFillPalettes.value(27).second.value(0).alpha() == 56 &&
                  morph2Pixel.red() > 10 && morph2Pixel.red() < 100 &&
                  morph2Pixel.green() > 20 && morph2Pixel.green() < 100 &&
                  morph2Pixel.blue() > 30 && morph2Pixel.blue() < 110,
              "DefineMorphShape2 bounds, alpha styles, or rendering were misdecoded");
        s.open(dir + "/morph2-line-style-demo.swf");
        check(s.movie->morphEdges.value(28).first.size() >= 3 &&
                  s.movie->morphEdges.value(28).second.size() >= 3 &&
                  s.movie->morphLineStyles.value(28).startColor == QColor(255, 0, 0, 255),
              "DefineMorphShape2 line-style payload shifted the edge streams");
        s.open(dir + "/morph-multiple-fills-demo.swf");
        check(s.movie->morphEdges.value(18).first.size() >= 3 &&
                  s.movie->morphFillPalettes.value(18).first.size() == 2 &&
                  s.movie->warnings.join(" ").indexOf("additional fill styles") < 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Multiple morph fill styles were not consumed safely");
        s.open(dir + "/morph-styled-demo.swf");
        check(s.movie->morphEdges.value(15).first.size() >= 3 &&
                  s.movie->morphEdges.value(15).first.size() ==
                      s.movie->morphEdges.value(15).second.size(),
              "Styled morph edge pairs were not retained");
        check(s.movie->morphFillColors.contains(15),
              "Styled morph fill colors were not retained");
        check(s.movie->morphEdgeStyles.contains(15) &&
                  !s.movie->morphEdgeStyles.value(15).first.isEmpty() &&
                  s.movie->morphEdgeStyles.value(15).first.front() == 1 &&
                  s.movie->morphFillPalettes.value(15).first.size() == 1,
              "Morph edge fill-style selections were not retained");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Styled morph render failed");
        s.open(dir + "/morph-gradient-demo.swf");
        check(s.movie->morphEdges.value(16).first.size() >= 3 &&
                  s.movie->morphFillColors.contains(16),
              "Gradient morph styles were not decoded");
        s.open(dir + "/morph-curved-gradient-demo.swf");
        const auto curvedMorphPaths = s.movie->morphPaths.value(29);
        const auto curvedMorphStart = curvedMorphPaths.isEmpty()
                                          ? QVector<QPointF>{}
                                          : curvedMorphPaths.front().start;
        const auto curvedMorphEdges = s.movie->morphEdges.value(29);
        check(curvedMorphPaths.size() == 1 &&
                  curvedMorphEdges.first.size() >= 10 &&
                  curvedMorphEdges.first[1].x() >= 0.1 &&
                  curvedMorphEdges.first[1].y() > 0. &&
                  curvedMorphEdges.first[1].x() > curvedMorphEdges.first[1].y() * 8. &&
                  curvedMorphStart.size() >= 3 &&
                  s.movie->morphPaths.value(29).front().start.size() ==
                      s.movie->morphPaths.value(29).front().end.size() &&
                  s.movie->morphFillPalettes.value(29).first.size() == 1 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Morph curved-edge operand order or paired gradient ratios were misdecoded");
        s.open(dir + "/morph-edge-kind-pair-demo.swf");
        const auto mixedKindPaths = s.movie->morphPaths.value(30);
        const auto mixedKindCurveCount = mixedKindPaths.isEmpty()
                                             ? 0
                                             : std::count(mixedKindPaths.front().startCurve.cbegin(),
                                                          mixedKindPaths.front().startCurve.cend(),
                                                          uint8_t{1});
        check(mixedKindPaths.size() == 2 &&
                  mixedKindPaths.front().start.size() == 7 &&
                  mixedKindPaths.front().end.size() == 7 &&
                  mixedKindPaths.front().startCurve == mixedKindPaths.front().endCurve &&
                  mixedKindPaths.front().startCurve.size() == 7 &&
                  mixedKindCurveCount == 2,
              "Mixed straight/curved morph edges were not paired by record index");
        check(mixedKindPaths.size() == 2 &&
                  mixedKindPaths[0].startStrokeOnly == mixedKindPaths[0].endStrokeOnly &&
                  mixedKindPaths[1].startStrokeOnly && mixedKindPaths[1].endStrokeOnly &&
                  mixedKindPaths[1].startLineStyle == 1 &&
                  mixedKindPaths[1].endLineStyle == 1,
              "Unstyled EndEdges did not preserve the paired morph stroke style");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Mixed straight/curved morph render failed");
        s.open(dir + "/morph-unequal-open-demo.swf");
        check(s.movie->morphEdges.value(17).first.size() ==
                      s.movie->morphEdges.value(17).second.size() &&
                  s.movie->morphEdges.value(17).first.size() >= 6 &&
                  s.movie->morphEdges.value(17).first.front() == QPointF(0, 0) &&
                  s.movie->morphEdges.value(17).first.back() == QPointF(0, 800) &&
                  s.movie->morphEdges.value(17).second.front() == QPointF(0, 0) &&
                  s.movie->morphEdges.value(17).second.back() == QPointF(-200, 300) &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Unequal/open morph edge topology was not resampled");
        s.open(dir + "/morph-contour-count-mismatch-swf3-demo.swf");
        const auto contourCountPaths = s.movie->morphPaths.value(18);
        const auto contourCountImage = s.movie->render(0, {650, 550});
        check(contourCountPaths.size() == 5,
              "Unequal morph contour counts dropped a start contour");
        const auto firstContourPixel = contourCountImage.pixelColor(110, 100);
        const auto lastContourPixel = contourCountImage.pixelColor(230, 100);
        check(firstContourPixel.red() > 200 && firstContourPixel.green() < 100 &&
                  lastContourPixel.red() > 200 && lastContourPixel.green() < 100,
              "Morph ratio zero did not render every start contour");
        s.open(dir + "/morph-contour-long-start-swf3-demo.swf");
        const auto longStartPaths = s.movie->morphPaths.value(19);
        const auto longStartImage = s.movie->render(0, {650, 550});
        const auto retainedLongStartPixel = longStartImage.pixelColor(310, 100);
        const auto unmatchedLongStartPixel = longStartImage.pixelColor(430, 100);
        check(longStartPaths.size() == 3,
              "Morph contours beyond the shorter EndEdges stream were retained");
        check(retainedLongStartPixel.red() > 200 && retainedLongStartPixel.green() < 100 &&
                  unmatchedLongStartPixel.red() > 240 &&
                  unmatchedLongStartPixel.green() > 240 &&
                  unmatchedLongStartPixel.blue() > 240,
              "Morph rendering continued past the shorter EndEdges stream");
        s.open(dir + "/morph-record-count-mismatch-swf3-demo.swf");
        const auto recordPairPaths = s.movie->morphPaths.value(20);
        const auto recordPairImage = s.movie->render(0, {650, 550});
        const auto crossedContourPixel = recordPairImage.pixelColor(125, 109);
        check(recordPairPaths.size() == 2,
              "Record-count mismatch fixture did not retain both styled contours");
        check(crossedContourPixel.red() > 200 && crossedContourPixel.green() < 100 &&
                  crossedContourPixel.blue() < 100,
              "Morph edges were paired by contour instead of ShapeRecord order");
        s.open(dir + "/morph-fill0-outline-move-demo.swf");
        const auto fill0MoveImage = s.movie->render(0, {650, 550});
        const auto fill0MoveFillPixel = fill0MoveImage.pixelColor(230, 110);
        const auto fill0MoveOutlinePixel = fill0MoveImage.pixelColor(230, 100);
        check(fill0MoveFillPixel.red() == 220 && fill0MoveFillPixel.green() == 180 &&
                  fill0MoveFillPixel.blue() == 100,
              "FillStyle0 lost the second morph contour after an EndEdges MoveTo");
        check(fill0MoveOutlinePixel.red() < 40 && fill0MoveOutlinePixel.green() < 40 &&
                  fill0MoveOutlinePixel.blue() < 40,
              "FillStyle0 morph outline lost the EndEdges MoveTo boundary");
        s.open(dir + "/morph-compound-fill-counters-demo.swf");
        const auto counterImage = s.movie->render(0, {650, 550});
        const auto counterFill = QColor(240, 40, 40);
        const auto counterBackground = QColor(10, 20, 30);
        check(counterImage.pixelColor(105, 105) == counterFill &&
                  counterImage.pixelColor(155, 105) == counterFill &&
                  counterImage.pixelColor(205, 105) == counterFill,
              "Compound morph fill lost one of its outer contours");
        check(counterImage.pixelColor(120, 120) == counterBackground &&
                  counterImage.pixelColor(170, 120) == counterBackground &&
                  counterImage.pixelColor(220, 120) == counterBackground,
              "Compound morph fill painted over its letter counters");
        s.open(dir + "/morph-gradient-clipped-demo.swf");
        check(s.movie->morphFillColors.contains(16) &&
                  s.movie->timeline.frames.front().value(1).clipDepth == 3 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped gradient morph fixture was not parsed or rendered");
        s.open(dir + "/morph-bitmap-clipped-demo.swf");
        check(s.movie->morphBitmapStyles.contains(19) &&
                  s.movie->morphBitmapStyles.value(19).bitmap == 30 &&
                  s.movie->timeline.frames.front().value(1).clipDepth == 3 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped bitmap morph fixture was not parsed or rendered");
        s.open(dir + "/morph-mixed-bitmap-gradient-demo.swf");
        check(s.movie->morphBitmapPalettes.value(25).size() == 1 &&
                  s.movie->morphFillPalettes.value(25).first.size() == 2 &&
                  s.movie->morphEdgeStyles.value(25).first.front() == 2 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Mixed bitmap/gradient morph styles were not bounded or rendered");
        s.open(dir + "/morph-unsupported-fill-demo.swf");
        check(s.playable && s.movie->morphFillPalettes.contains(20) &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Unsupported morph fill style did not use a bounded fallback palette");
        s.open(dir + "/morph-recoverable-edge-demo.swf");
        check(s.movie->morphEdges.value(26).first.size() >= 3 &&
                  s.movie->morphEdges.value(26).first.size() ==
                      s.movie->morphEdges.value(26).second.size() &&
                  s.movie->assets.back().detail == "interpolated styled edges",
              "Recoverable morph edge padding was not decoded as a contour");
        s.open(dir + "/morph-malformed-edge-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Morph-shape interpolation unavailable") &&
                  s.movie->morphBounds.contains(20) &&
                  s.movie->assets.back().detail == "bounds fallback",
              "Malformed morph edge offset was not diagnosed safely");
        s.open(dir + "/morph-malformed-playback-demo.swf");
        check(s.movie->warnings.join(" ").contains("Morph-shape interpolation unavailable") &&
                  s.movie->morphBounds.contains(20) &&
                  s.movie->assets.back().detail == "bounds fallback",
              "Malformed optional morph playback fixture lost its bounded fallback");
        check(s.playable && !s.paused,
              "An isolated malformed morph prevented the SWF 4 root timeline from playing");
        s.advance(0.04);
        check(s.debugScalarState().value(QStringLiteral("avm1.clip._root.currentFrame")).toDouble() == 2.,
              "SWF 4 root timeline did not advance past an isolated malformed morph");
        s.open(dir + "/interactive-placeholder-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Button behavior") &&
                  s.movie->warnings.join(" ").contains("EditText rendering"),
              "Interactive placeholder demo was not classified correctly");
        check(!s.movie->buttonAssets.isEmpty() &&
                  s.movie->buttonActions.contains(*s.movie->buttonAssets.cbegin()) &&
                  s.movie->buttonActionRecords.value(*s.movie->buttonAssets.cbegin()).size() == 2 &&
                  s.movie->buttonActionRecords.value(*s.movie->buttonAssets.cbegin())[0].opcode == 6 &&
                  s.movie->buttonActionRecords.value(*s.movie->buttonAssets.cbegin())[1].opcode == 7,
              "Button action records were not preserved");
        // Armor Games movies are optional, proprietary demo assets. Keep their
        // long-running gameplay probes behind one opt-in switch while current
        // work targets AVM1 titles. The BTTD checkpoint can use either archive
        // folder or the legacy standalone SWFs copy.
        {
            const auto repoRoot = QDir(dir).absoluteFilePath("../..");
            const QStringList bubbleCandidates = {
                QDir(repoRoot).filePath("SWF GAMES/Bubble Tanks/bubble-tanks-tower-d-13734.swf"),
                QDir(repoRoot).filePath("SWF GAMES/Armor Games/bubble-tanks-tower-d-13734.swf"),
                QDir(repoRoot).filePath("SWFs/bubble-tanks-tower-d-13734.swf")};
            const auto bubblePath = std::find_if(
                bubbleCandidates.cbegin(), bubbleCandidates.cend(),
                [](const QString &candidate) { return QFile::exists(candidate); });
            const auto bubbleLog = nsr::Logger::global().scoped("tests.bubble");
            const auto bubbleLogPath = qEnvironmentVariable("NSR_TEST_LOG");
            if (!bubbleLogPath.isEmpty())
                bubbleLog.setFile(bubbleLogPath.toStdString());
            bubbleLog.debug("candidate=" + (bubblePath == bubbleCandidates.cend()
                                                  ? QString("<none>")
                                                  : *bubblePath)
                                .toStdString() +
                            " exists=" + std::to_string(bubblePath != bubbleCandidates.cend() ? 1 : 0));
            // Set NSR_TEST_ARMOR_GAMES=1 to opt into these large AS3 probes.
            // Preserve the old variable as a transition alias for local scripts.
            if (bubblePath != bubbleCandidates.cend() &&
                (qEnvironmentVariableIsSet("NSR_TEST_ARMOR_GAMES") ||
                 qEnvironmentVariableIsSet("NSR_TEST_BUBBLE_TANKS"))) {
                nsr::AvmSession bubble;
                bubble.open(*bubblePath);
                bubbleLog.info("opened Bubble Tanks SWF");
                check(bubble.movie->morphEdges.contains(708) &&
                          bubble.movie->morphEdges.contains(1326) &&
                          bubble.movie->morphPaths.contains(708) &&
                          bubble.movie->morphPaths.contains(1326) &&
                          !bubble.movie->warnings.join(" ").contains(
                              "Morph-shape interpolation unavailable for 708") &&
                          !bubble.movie->warnings.join(" ").contains(
                              "Morph-shape interpolation unavailable for 1326"),
                      "Bubble Tanks MorphShape 708/1326 edge streams were not decoded");
                const auto externalValue = bubble.avm2GlobalProperty(0, "ExternalInterface");
                const auto external = std::get_if<nsr::AvmObjectPtr>(&externalValue);
                check(external && *external && !nsr::avmTruthy((*external)->get("available")) &&
                          std::holds_alternative<nsr::AvmFunction>((*external)->get("call")),
                      "Bubble Tanks offline ExternalInterface fallback was not installed");
                bubbleLog.debug("stage value index=" +
                                std::to_string(bubble.avm2GlobalProperty(0, "stage").index()) +
                                " root value index=" +
                                std::to_string(bubble.avm2GlobalProperty(0, "root").index()));
                const auto stageValue = bubble.avm2GlobalProperty(0, "stage");
                if (const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
                    stage && *stage)
                    bubbleLog.debug("stage properties=" + (*stage)->propertyNames().join(',').toStdString() +
                                    " children=" + std::to_string((*stage)->childCount()));
                if (const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
                    stage && *stage) {
                    const auto rootValueForBinding = bubble.avm2GlobalProperty(0, "root");
                    const auto rootForBinding = std::get_if<nsr::AvmObjectPtr>(&rootValueForBinding);
                    nsr::AvmObjectPtr child;
                    size_t offlineChildCount = 0;
                    QStringList offlineChildDetails;
                    QStringList rootChildDetails;
                    if (rootForBinding && *rootForBinding)
                        for (size_t i = 0; i < (*rootForBinding)->childCount(); ++i) {
                            const auto candidate = (*rootForBinding)->childAt(i);
                            if (!candidate)
                                continue;
                            rootChildDetails << QString("%1:%2")
                                                    .arg(nsr::avmNumber(candidate->get("characterId")))
                                                    .arg(candidate->type()
                                                             ? candidate->type()->metadata().name
                                                             : QString("<none>"));
                            if (nsr::avmTruthy(candidate->get("__offlineService"))) {
                                ++offlineChildCount;
                                offlineChildDetails << QString("%1:%2")
                                                          .arg(candidate->type()
                                                                   ? candidate->type()->metadata().name
                                                                   : QString("<none>"))
                                                          .arg(candidate->propertyNames().join(','));
                            }
                            if (nsr::avmNumber(candidate->get("characterId")) == 1982.)
                                child = candidate;
                        }
                    const auto rootParentValue = rootForBinding && *rootForBinding
                                                     ? (*rootForBinding)->get("parent")
                                                     : nsr::AvmValue{};
                    const auto rootParent = std::get_if<nsr::AvmObjectPtr>(&rootParentValue);
                    check(rootForBinding && *rootForBinding &&
                              rootParent && *rootParent == *stage,
                          "Bubble Tanks document root was not attached to Stage");
                    const auto offlineChildrenFailure =
                        "Bubble Tanks document root child count=" +
                        std::to_string(rootForBinding && *rootForBinding
                                           ? (*rootForBinding)->childCount()
                                           : 0) +
                        " children=[" + rootChildDetails.join(" | ").toStdString() +
                        "] offline service placeholders=[" +
                        offlineChildDetails.join(" | ").toStdString() + "]";
                    check(rootForBinding && *rootForBinding && (*rootForBinding)->childCount() >= 4 &&
                              offlineChildCount == 0,
                          offlineChildrenFailure.c_str());
                    check(child && nsr::avmNumber(child->get("characterId")) == 1982,
                          "Bubble Tanks bound timeline child was not attached to document root");
                    nsr::AvmObjectPtr nestedMainMenu;
                    for (size_t i = 0; child && i < child->childCount(); ++i) {
                        const auto nested = child->childAt(i);
                        if (nested && nsr::avmNumber(nested->get("characterId")) == 504.)
                            nestedMainMenu = nested;
                    }
                    check(nestedMainMenu && nestedMainMenu->type() &&
                              nestedMainMenu->type()->metadata().name == "MainMenu",
                          "Bubble Tanks nested MainMenu symbol was not constructed");
                    const auto buttonValue = nestedMainMenu ? nestedMainMenu->get("_-C6") : nsr::AvmValue{};
                    const auto button = std::get_if<nsr::AvmObjectPtr>(&buttonValue);
                    const auto innerValue = button && *button ? (*button)->get("inner_mc") : nsr::AvmValue{};
                    const auto inner = std::get_if<nsr::AvmObjectPtr>(&innerValue);
                    check(button && *button && inner && *inner && (*inner)->contains("rollover_txt"),
                          "Bubble Tanks named MainMenu timeline children were not bound");
                    nsr::AvmObjectPtr developerButton;
                    std::function<void(const nsr::AvmObjectPtr &)> findDeveloperButton;
                    findDeveloperButton = [&](const nsr::AvmObjectPtr &object) {
                        if (!object || developerButton)
                            return;
                        if (nsr::avmNumber(object->get("characterId")) == 487.) {
                            developerButton = object;
                            return;
                        }
                        for (size_t i = 0; i < object->childCount(); ++i)
                            findDeveloperButton(object->childAt(i));
                    };
                    findDeveloperButton(nestedMainMenu);
                    check(developerButton && nsr::avmNumber(developerButton->get("width")) > 0. &&
                              nsr::avmNumber(developerButton->get("height")) > 0.,
                          "Bubble Tanks nested listener target did not receive character bounds");
                    check(child && child->contains("addChild") && rootForBinding &&
                              (*rootForBinding)->contains("addChild"),
                          "Bubble Tanks document display objects did not expose receiver-local child APIs");
                    const auto hitTest = child ? child->get("hitTestPoint") : nsr::AvmValue{};
                    const auto hit = std::get_if<nsr::AvmFunction>(&hitTest);
                    const auto hitX = nsr::avmNumber(child->get("x"));
                    const auto hitY = nsr::avmNumber(child->get("y"));
                    const auto hitWidth = nsr::avmNumber(child->get("width"));
                    const auto hitHeight = nsr::avmNumber(child->get("height"));
                    const auto insideX = hitX + hitWidth * nsr::avmNumber(child->get("scaleX")) / 2.;
                    const auto insideY = hitY + hitHeight * nsr::avmNumber(child->get("scaleY")) / 2.;
                    const auto ownershipHit = hit ? (*hit)({insideX, insideY}) : 0.;
                    const auto hitOwnershipFailure =
                        "Bubble Tanks bound timeline child hit-test bounds mismatch: "
                        "hit=" + std::to_string(ownershipHit) + " visible=" +
                        (nsr::avmTruthy(child->get("visible")) ? "1" : "0") + " onStage=" +
                        (child->onStage() ? "1" : "0") + " x=" +
                        std::to_string(hitX) + " y=" + std::to_string(hitY) + " width=" +
                        std::to_string(hitWidth) + " height=" + std::to_string(hitHeight) + " scale=" +
                        std::to_string(nsr::avmNumber(child->get("scaleX"))) + "," +
                        std::to_string(nsr::avmNumber(child->get("scaleY")));
                    check(hit && ownershipHit != 0., hitOwnershipFailure.c_str());
                    check(hit && (*hit)({insideX, insideY}) != 0. &&
                              (*hit)({900., 900.}) == 0. && (*hit)({10., 10.}) == 0.,
                          "Bubble Tanks display-tree collision bounds were not deterministic");
                    const auto frameScriptsValue = child ? child->get("__frameScripts") : nsr::AvmValue{};
                    const auto frameScripts = std::get_if<nsr::AvmObjectPtr>(&frameScriptsValue);
                    bubbleLog.debug("bound child properties=" +
                                    (child ? child->propertyNames().join(',') : QString("<none>")).toStdString());
                    bubbleLog.debug("frame script properties=" +
                                    (frameScripts && *frameScripts ? (*frameScripts)->propertyNames().join(',')
                                                                    : QString("<none>")).toStdString());
                    check(child->contains("frame1") && child->contains("frame2") && frameScripts &&
                              *frameScripts && (*frameScripts)->contains("0") &&
                              (*frameScripts)->contains("1"),
                          "Bubble Tanks frame callbacks were not bound or registered");
                    bubble.advance(4.0 / bubble.movie->swf.fps);
                    check(!nsr::avmTruthy((*rootForBinding)->get("playing")) &&
                              nsr::avmNumber((*rootForBinding)->get("currentFrame")) == 1.,
                          "Bubble Tanks root stop was bypassed during offline startup");
                    check(!nsr::avmTruthy(nestedMainMenu->get("__timelinePlaced")) &&
                              !nestedMainMenu->onStage(),
                          "Bubble Tanks menu child was placed before its stopped parent timeline reached birth");
                    // A separate manual resume is diagnostic only: it exercises
                    // display-list content beyond the authored root stop while
                    // keeping the normal startup assertion above intact.
                    nsr::avmCall((*rootForBinding)->get("play"), {});
                    nsr::avmCall(child->get("play"), {});
                    bubble.advance(4.0 / bubble.movie->swf.fps);
                    check(nsr::avmTruthy(nestedMainMenu->get("__timelinePlaced")) &&
                              nestedMainMenu->onStage(),
                          "Bubble Tanks menu child did not enter Stage after diagnostic root resume");
                    nsr::AvmObjectPtr stoppedTimelineParent;
                    nsr::AvmObjectPtr independentTimelineChild;
                    std::function<void(const nsr::AvmObjectPtr &, const nsr::AvmObjectPtr &)> findIndependentChild;
                    findIndependentChild = [&](const nsr::AvmObjectPtr &object,
                                               const nsr::AvmObjectPtr &parent) {
                        if (!object || independentTimelineChild)
                            return;
                        const auto id = nsr::avmNumber(object->get("characterId"));
                        if (id == 450.) {
                            independentTimelineChild = object;
                            stoppedTimelineParent = parent;
                            return;
                        }
                        for (size_t i = 0; i < object->childCount(); ++i)
                            findIndependentChild(object->childAt(i), object);
                    };
                    findIndependentChild(child, {});
                    check(stoppedTimelineParent && independentTimelineChild &&
                              !nsr::avmTruthy(stoppedTimelineParent->get("playing")) &&
                              nsr::avmTruthy(independentTimelineChild->get("playing")),
                          "Bubble Tanks independent child-playhead probe did not find the expected stopped parent");
                    const auto independentStartFrame =
                        nsr::avmNumber(independentTimelineChild->get("currentFrame"));
                    for (int frame = 0; frame < 4; ++frame)
                        bubble.advance(1.0 / bubble.movie->swf.fps);
                    check(nsr::avmNumber(independentTimelineChild->get("currentFrame")) !=
                              independentStartFrame,
                          "Bubble Tanks playing child froze while its parent MovieClip was stopped");
                    bubbleLog.debug("bound timeline child characterId=1982 hit-test=true");
                }
                const auto rootValue = bubble.avm2GlobalProperty(0, "root");
                if (const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
                    root && *root) {
                    bubbleLog.debug("root properties=" + (*root)->propertyNames().join(',').toStdString() +
                                    " children=" + std::to_string((*root)->childCount()) +
                                    " currentFrame=" + std::to_string(nsr::avmNumber((*root)->get("currentFrame"))));
                    for (const auto &name : (*root)->propertyNames()) {
                        const auto value = (*root)->get(name);
                        if (std::holds_alternative<double>(value) ||
                            std::holds_alternative<QString>(value))
                            bubbleLog.debug("root." + name.toStdString() + "=" +
                                            nsr::avmString(value).toStdString());
                    }
                }
                check(bubble.movie && bubble.playable, "Bubble Tanks did not open as playable");
                check(bubble.compilation.rejected < int(bubble.movie->abc.front().bodies.size()),
                      "Bubble Tanks compatibility regression rejected every method");
                check(bubble.compilation.rejected <= 4390,
                      "Bubble Tanks rejected-method count regressed");
                const auto coverage = bubble.compilation.coverageReport();
                check(bubble.compilation.rejected == 0 ||
                          std::any_of(coverage.cbegin(), coverage.cend(),
                                      [](const QString &line) { return line.startsWith("class:"); }),
                      "Bubble Tanks AVM2 rejection coverage was not reported");
                check(std::all_of(coverage.cbegin(), coverage.cend(), [](const QString &line) {
                          return line.startsWith("class:") || line.startsWith("error:") ||
                                 line.startsWith("opcode:");
                      }),
                      "Bubble Tanks rejection coverage contains an ungrouped diagnostic");
                check(std::none_of(coverage.cbegin(), coverage.cend(), [](const QString &line) {
                          return line.startsWith("error:Unsupported opcode 0x10") ||
                                 line.startsWith("error:Unsupported opcode 0x46") ||
                                 line.startsWith("error:Unsupported opcode 0x5D") ||
                                 line.startsWith("error:Unsupported opcode 0x5d") ||
                                 line.startsWith("error:Unsupported opcode 0x60") ||
                                 line.startsWith("error:Unsupported opcode 0x66");
                      }),
                      "Bubble Tanks property and branch methods were still rejected");
                const auto title = bubble.movie->render(bubble.tick, bubble.resolution);
                check(!title.isNull() && title.size() == bubble.resolution,
                      "Bubble Tanks title screen did not render");
                for (uint64_t probeTick : {uint64_t(0), uint64_t(25), uint64_t(50),
                                           uint64_t(75), uint64_t(100), uint64_t(150),
                                           uint64_t(200)}) {
                    const auto frame = bubble.movie->render(probeTick, bubble.resolution);
                    bubbleLog.debug("timeline frame probe tick=" + std::to_string(probeTick) +
                                    " digest=" +
                                    QCryptographicHash::hash(
                                        QByteArrayView(reinterpret_cast<const char *>(frame.constBits()),
                                                       frame.sizeInBytes()),
                                        QCryptographicHash::Sha256)
                                        .toHex()
                                        .toStdString());
                }
                bubble.enqueueInput({"mouse", 325, 275, true});
                bubble.enqueueInput({"mouse", 325, 275, false});
                bubble.advance(1.0 / 50.0);
                check(bubble.takeInput().empty(), "Bubble Tanks menu input was not consumed");
                for (int frame = 0; frame < 10; ++frame)
                    bubble.advance(1.0 / 50.0);
                check(!bubble.movie->render(bubble.tick, bubble.resolution).isNull() &&
                          !bubble.movie->sounds.isEmpty(),
                      "Bubble Tanks gameplay checkpoint did not advance or expose sound assets");
                const auto gameplayTick = bubble.tick;
                const auto gameplayImage = bubble.movie->render(bubble.tick, bubble.resolution);
                bubbleLog.debug("gameplay checkpoint tick=" + std::to_string(gameplayTick));
                bubble.enqueueInput({"key:RIGHT", 0, 0, true});
                bubble.enqueueInput({"key:RIGHT", 0, 0, false});
                bubble.enqueueInput({"mouse", 460, 300, true});
                bubble.enqueueInput({"mouse", 460, 300, false});
                bubble.advance(4.0 / 50.0);
                const auto movementImage = bubble.movie->render(bubble.tick, bubble.resolution);
                bubbleLog.debug("movement/shooting checkpoint tick=" + std::to_string(bubble.tick));
                check(bubble.tick > gameplayTick && bubble.takeInput().empty() &&
                          !movementImage.isNull(),
                      "Bubble Tanks gameplay movement/shooting input checkpoint failed");
                // Drive repeated shots and movement through a target area. The
                // collision checkpoint is intentionally launcher-facing: it
                // must advance the game, alter the rendered state, and remain
                // safe when the target is hit or missed by the fallback hit test.
                const auto collisionStart = bubble.tick;
                const auto collisionStartTime = std::chrono::steady_clock::now();
                for (int frame = 0; frame < 75; ++frame) {
                    if ((frame % 5) == 0) {
                        bubble.enqueueInput({"mouse", 500, 300, true});
                        bubble.enqueueInput({"mouse", 500, 300, false});
                    }
                    bubble.enqueueInput({"key:RIGHT", 0, 0, true});
                    bubble.advance(1.0 / 50.0);
                }
                const auto collisionImage = bubble.movie->render(bubble.tick, bubble.resolution);
                const auto collisionElapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                                   std::chrono::steady_clock::now() -
                                                   collisionStartTime)
                                                   .count();
                bubbleLog.debug("collision safety checkpoint tick=" + std::to_string(bubble.tick));
                bubbleLog.debug("collision frame batch elapsed=" +
                                std::to_string(collisionElapsed) + "us");
                check(bubble.tick > collisionStart && !collisionImage.isNull() &&
                          collisionImage != movementImage && bubble.takeInput().empty(),
                      "Bubble Tanks collision checkpoint did not advance safely");
                // A longer run crosses the stage clock and must preserve a
                // renderable, progressing scene even when a full stage script
                // is not available to the native runtime yet.
                const auto transitionStart = bubble.tick;
                for (int frame = 0; frame < 150; ++frame)
                    bubble.advance(1.0 / 50.0);
                const auto transitionImage = bubble.movie->render(bubble.tick, bubble.resolution);
                bubbleLog.debug("stage clock checkpoint tick=" + std::to_string(bubble.tick));
                check(bubble.tick > transitionStart && !transitionImage.isNull(),
                      "Bubble Tanks stage-transition checkpoint did not progress");
                bubble.pause(nsr::PauseReason::Game);
                const auto stageFrame = bubble.tick;
                const auto statePath = QDir(repoRoot).filePath(".bubble-tanks-test.nsstate");
                bubble.save(statePath);
                check(bytes(statePath).size() > 4 * 1024 * 1024,
                      "Bubble Tanks snapshot no longer exercises the large-state restore limit");
                nsr::AvmSession bubbleRestored;
                bubbleRestored.restore(statePath);
                check(bubbleRestored.paused && bubbleRestored.pauseReason == nsr::PauseReason::Game &&
                          bubbleRestored.tick == stageFrame &&
                          !bubbleRestored.movie->render(bubbleRestored.tick, bubbleRestored.resolution).isNull(),
                      "Bubble Tanks progress save state did not restore");
                QFile::remove(statePath);
                // Restarting the current stage is represented by returning to
                // the first timeline frame when no ActionScript label is
                // available. This also verifies that the title/game display
                // remains renderable after a restart operation.
                bubble.tick = 0;
                bubble.resume();
                check(!bubble.movie->render(bubble.tick, bubble.resolution).isNull(),
                      "Bubble Tanks stage restart render failed");
            }
            if (!bubbleLogPath.isEmpty())
                bubbleLog.closeFile();
        }
        nsr::AvmSession clipActionSession;
        clipActionSession.open(dir + "/clip-action-demo.swf");
        check(clipActionSession.movie->clipActions.contains(1) &&
                  clipActionSession.movie->clipActionRecords.value(1).size() == 1 &&
                  clipActionSession.movie->clipActionRecords.value(1).front().opcode == 6,
              "ClipAction payload was not preserved");
        clipActionSession.open(dir + "/clip-action-short-flags-demo.swf");
        check(clipActionSession.movie->clipActionRecords.value(1).size() == 1 &&
                  clipActionSession.movie->clipActionRecords.value(1).front().opcode == 6,
              "Legacy short ClipAction flags were not decoded");
        clipActionSession.open(dir + "/clip-action-truncated-tail-demo.swf");
        check(clipActionSession.movie->clipActionRecords.value(1).size() == 1 &&
                  clipActionSession.movie->clipActionRecords.value(1).front().opcode == 4,
              "Valid ClipAction handlers were discarded with a truncated tail");
        {
            QByteArray noOperandActions;
            QVector<uint8_t> noOperandOpcodes;
            const auto appendOpcodeRange = [&](uint8_t first, uint8_t last) {
                for (unsigned code = first; code <= last; ++code) {
                    noOperandActions.append(char(code));
                    noOperandOpcodes.push_back(uint8_t(code));
                }
            };
            appendOpcodeRange(0x04, 0x15);
            appendOpcodeRange(0x17, 0x18);
            appendOpcodeRange(0x1c, 0x1d);
            appendOpcodeRange(0x20, 0x2c);
            appendOpcodeRange(0x2d, 0x2d); // JPEXS Flash Lite FSCommand2.
            appendOpcodeRange(0x30, 0x37);
            appendOpcodeRange(0x3a, 0x55);
            appendOpcodeRange(0x60, 0x69);
            const auto longAfterShortStream = nsr::Movie::decodeActionRecords(
                noOperandActions + QByteArray::fromHex("810200010006"));
            bool allShortActionsBounded =
                longAfterShortStream.size() == noOperandOpcodes.size() + 2;
            for (qsizetype index = 0; allShortActionsBounded &&
                                      index < noOperandOpcodes.size(); ++index) {
                allShortActionsBounded =
                    longAfterShortStream[index].opcode == noOperandOpcodes[index] &&
                    longAfterShortStream[index].payload.isEmpty() &&
                    longAfterShortStream[index].offset == uint32_t(index);
            }
            const auto longAfterShortIndex = noOperandOpcodes.size();
            check(allShortActionsBounded &&
                      longAfterShortStream[longAfterShortIndex].opcode == 0x81 &&
                      longAfterShortStream[longAfterShortIndex].payload.size() == 2 &&
                      longAfterShortStream[longAfterShortIndex + 1].opcode == 0x06 &&
                      longAfterShortStream[longAfterShortIndex + 1].offset ==
                          uint32_t(noOperandOpcodes.size() + 5),
                  "Standard AVM1 operandless action ranges shifted the next long record");
            const auto swf3Operandless = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("04050607080906"), 3);
            const auto swf1Play = nsr::Movie::decodeActionRecords(QByteArray::fromHex("06"), 1);
            const auto defaultVersionPlay = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("06"));
            const auto swf1StopSounds = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("09"), 1);
            const auto swf2StopSounds = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("09"), 2);
            const auto swf1Schema = nsr::Avm1ActionSchema::forSwfVersion(1);
            const auto unspecifiedSchema = nsr::Avm1ActionSchema::forSwfVersion(0);
            const auto swf2Schema = nsr::Avm1ActionSchema::forSwfVersion(2);
            const auto swf3Schema = nsr::Avm1ActionSchema::forSwfVersion(3);
            const auto swf4Schema = nsr::Avm1ActionSchema::forSwfVersion(4);
            const auto swf5Schema = nsr::Avm1ActionSchema::forSwfVersion(5);
            const auto swf6Schema = nsr::Avm1ActionSchema::forSwfVersion(6);
            const auto swf7Schema = nsr::Avm1ActionSchema::forSwfVersion(7);
            const auto swf6StrictEquals = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("66"), 6);
            const auto flashLiteStrictModeV1 = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("8901000106"), 1);
            const auto swf3EmptyPush = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("960000"), 3);
            const auto malformedGotoFrame = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("81010001"), 3);
            const auto gotoFrameFields = swf3Schema->actions[0x81]
                                             .operandShape.value("fields").toArray();
            const auto getUrlFields = swf3Schema->actions[0x83]
                                          .operandShape.value("fields").toArray();
            check(unspecifiedSchema == swf3Schema &&
                      swf1Schema->swfVersion == 1 &&
                      swf1Schema->actions[0x01].defined &&
                      swf1Schema->actions[0x01].available &&
                      swf1Schema->actions[0x01].introducedVersion == 0 &&
                      swf1Schema->actions[0x01].provider == "NativeSwfRunner" &&
                      swf2Schema->actions[0x01].available &&
                      swf1Schema->actions[0x06].available &&
                      swf1Schema->actions[0x08].available &&
                      !swf1Schema->actions[0x09].defined &&
                      swf2Schema->actions[0x08].available &&
                      !swf2Schema->actions[0x09].defined &&
                      swf3Schema->actions[0x09].available &&
                      swf1Schema->actions[0x2d].defined &&
                      swf1Schema->actions[0x2d].available &&
                      swf1Schema->actions[0x2d].introducedVersion == 0 &&
                      swf1Schema->actions[0x2d].provider == "JPEXS Flash Lite" &&
                      swf2Schema->actions[0x2d].available &&
                      swf3Schema->actions[0x2d].defined &&
                      swf1Schema->actions[0x89].defined &&
                      swf1Schema->actions[0x89].available &&
                      swf1Schema->actions[0x89].introducedVersion == 0 &&
                      swf1Schema->actions[0x89].provider == "JPEXS Flash Lite" &&
                      swf3Schema->actions[0x89].defined &&
                      swf4Schema->swfVersion == 4 &&
                      !swf3Schema->actions[0x0a].defined &&
                      swf4Schema->actions[0x0a].available &&
                      !swf4Schema->actions[0x40].defined &&
                      swf5Schema->actions[0x40].available &&
                      !swf5Schema->actions[0x66].defined &&
                      swf6Schema->actions[0x66].available &&
                      !swf6Schema->actions[0x8e].defined &&
                      swf7Schema->actions[0x8e].available &&
                      swf7Schema->actions[0x8e].recordLayout ==
                          nsr::Avm1RecordLayout::DefineFunction2 &&
                      swf6StrictEquals.size() == 1 &&
                      swf6StrictEquals.front().schemaApplied &&
                      swf6StrictEquals.front().available &&
                      swf3Schema->actions[0x08].available &&
                      swf3Schema->actions[0x8b].available &&
                      swf3Schema->actions[0x08].disposition ==
                          nsr::Avm1ActionDisposition::Implemented &&
                      swf3Schema->actions[0x81].operandShape.value("kind").toString() ==
                          QStringLiteral("fixed") &&
                      gotoFrameFields.size() == 1 &&
                      gotoFrameFields.at(0).toObject().value("encoding").toString() ==
                          QStringLiteral("u16le") &&
                      getUrlFields.size() == 2 &&
                      getUrlFields[0].toObject().value("encoding").toString() ==
                          QStringLiteral("cstring") &&
                      getUrlFields[1].toObject().value("encoding").toString() ==
                          QStringLiteral("cstring"),
                  "Inherited SWF 1-7 AVM1 profiles lost action availability or operand shapes");
            check(swf1Play.size() == 1 && swf1Play.front().schemaApplied &&
                      swf1Play.front().schemaDefined && swf1Play.front().available &&
                      swf1Play.front().validation == nsr::Avm1RecordValidation::Valid &&
                      defaultVersionPlay.size() == 1 &&
                      defaultVersionPlay.front().schemaDefined &&
                      defaultVersionPlay.front().validation ==
                          nsr::Avm1RecordValidation::Valid &&
                      defaultVersionPlay.front().swfVersion == 3 &&
                      swf1StopSounds.size() == 1 && swf1StopSounds.front().schemaDefined &&
                      swf1StopSounds.front().available &&
                      swf1StopSounds.front().validation == nsr::Avm1RecordValidation::Valid &&
                      swf2StopSounds.size() == 1 && swf2StopSounds.front().schemaDefined &&
                      swf2StopSounds.front().available &&
                      swf2StopSounds.front().validation == nsr::Avm1RecordValidation::Valid &&
                      swf3EmptyPush.size() == 1 && swf3EmptyPush.front().schemaDefined &&
                      swf3EmptyPush.front().available &&
                      swf3EmptyPush.front().validation == nsr::Avm1RecordValidation::Valid &&
                      malformedGotoFrame.size() == 1 &&
                      malformedGotoFrame.front().validation ==
                          nsr::Avm1RecordValidation::InvalidOperands,
                  "Ruffle-compatible AVM1 decoding rejected a known action by SWF version");
            check(nsr::validateAvm1Operands(swf3Schema->actions[0x81].operandShape,
                                            QByteArray::fromHex("0100")) &&
                      !nsr::validateAvm1Operands(swf3Schema->actions[0x81].operandShape,
                                                 QByteArray::fromHex("01")) &&
                      !nsr::validateAvm1Operands(swf3Schema->actions[0x81].operandShape,
                                                 QByteArray::fromHex("010000")) &&
                      nsr::validateAvm1Operands(swf3Schema->actions[0x83].operandShape,
                                                QByteArray::fromHex("61006200")) &&
                      !nsr::validateAvm1Operands(swf3Schema->actions[0x83].operandShape,
                                                 QByteArray::fromHex("610062")) &&
                      !nsr::validateAvm1Operands(swf3Schema->actions[0x83].operandShape,
                                                 QByteArray::fromHex("6100620000")),
                  "SWF 3 JSON operand shapes accepted short, unterminated, or trailing operands");
            check(nsr::validateAvm1Operands(swf4Schema->actions[0x96].operandShape,
                                            QByteArray::fromHex("0068656c6c6f00"), 4) &&
                      !nsr::validateAvm1Operands(swf4Schema->actions[0x96].operandShape,
                                                 QByteArray::fromHex("0501"), 4) &&
                      nsr::validateAvm1Operands(swf5Schema->actions[0x96].operandShape,
                                                QByteArray::fromHex("0501"), 5) &&
                      nsr::validateAvm1Operands(swf4Schema->actions[0x9f].operandShape,
                                                QByteArray::fromHex("01"), 4) &&
                      nsr::validateAvm1Operands(swf4Schema->actions[0x9f].operandShape,
                                                QByteArray::fromHex("020000"), 4) &&
                      !nsr::validateAvm1Operands(swf4Schema->actions[0x9f].operandShape,
                                                 QByteArray::fromHex("010000"), 4),
                  "SWF4/5 tagged or conditional AVM1 operand profiles rejected valid records");
            check(nsr::validateAvm1Operands(swf5Schema->actions[0x9b].operandShape,
                                            QByteArray::fromHex("000000010000"), 5) &&
                      !nsr::validateAvm1Operands(swf5Schema->actions[0x9b].operandShape,
                                                 QByteArray::fromHex("0000000100"), 5) &&
                      nsr::validateAvm1Operands(swf7Schema->actions[0x8e].operandShape,
                                                QByteArray::fromHex("000000000000010000"), 7),
                  "SWF5/7 extended AVM1 operand profiles rejected valid function bodies");
            check(swf3Operandless.size() == 7 && swf3Operandless[0].opcode == 0x04 &&
                      swf3Operandless[1].opcode == 0x05 &&
                      swf3Operandless[2].opcode == 0x06 &&
                      swf3Operandless[3].opcode == 0x07 &&
                      swf3Operandless[4].opcode == 0x08 &&
                      swf3Operandless[5].opcode == 0x09 &&
                      swf3Operandless[6].opcode == 0x06 &&
                      swf3Operandless[6].offset == 6 &&
                      std::all_of(swf3Operandless.cbegin(), swf3Operandless.cend(),
                                  [](const nsr::ActionRecord &record) {
                                      return record.payload.isEmpty() && record.schemaDefined &&
                                             record.available;
                                  }),
                  "SWF 3 operandless actions consumed bytes or shifted following records");
            const auto flashLiteShortAction =
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("2d06"), 1);
            check(flashLiteShortAction.size() == 2 &&
                      flashLiteShortAction[0].opcode == 0x2d &&
                      flashLiteShortAction[0].payload.isEmpty() &&
                      flashLiteShortAction[0].schemaApplied &&
                      flashLiteShortAction[0].available &&
                      flashLiteShortAction[1].opcode == 0x06 &&
                      flashLiteShortAction[1].offset == 1,
                  "Flash Lite FSCommand2 short-action boundary consumed a payload");
            check(flashLiteStrictModeV1.size() == 2 &&
                      flashLiteStrictModeV1[0].opcode == 0x89 &&
                      flashLiteStrictModeV1[0].payload == QByteArray::fromHex("01") &&
                      flashLiteStrictModeV1[0].available &&
                      flashLiteStrictModeV1[1].opcode == 0x06 &&
                      flashLiteStrictModeV1[1].offset == 4,
                  "Unversioned Flash Lite StrictMode metadata used a false SWF 3 minimum");
            const auto swf3Actions = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("81020001008308006100626c616e6b0006"), 3);
            check(swf3Actions.size() == 3 && swf3Actions[0].opcode == 0x81 &&
                      swf3Actions[0].payload.size() == 2 && swf3Actions[1].opcode == 0x83 &&
                      swf3Actions[1].payload.size() == 8 && swf3Actions[2].opcode == 0x06 &&
                      swf3Actions[2].offset == 16,
                  "SWF 3 GotoFrame/GetURL payload widths shifted the following action");
            const auto swf3StringAndWaitActions = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("8a03000200018b020078008c0300676f0006"), 3);
            check(swf3StringAndWaitActions.size() == 4 &&
                      swf3StringAndWaitActions[0].payload.size() == 3 &&
                      swf3StringAndWaitActions[1].opcode == 0x8b &&
                      swf3StringAndWaitActions[1].payload == QByteArray::fromHex("7800") &&
                      swf3StringAndWaitActions[2].opcode == 0x8c &&
                      swf3StringAndWaitActions[2].payload == QByteArray::fromHex("676f00") &&
                      swf3StringAndWaitActions[3].opcode == 0x06 &&
                      swf3StringAndWaitActions[3].offset == 17,
                  "SWF 3 WaitForFrame/SetTarget/GotoLabel widths shifted the next action");
            bool truncatedSwf3ActionRejected = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("81020001"), 3);
            } catch (...) {
                truncatedSwf3ActionRejected = true;
            }
            check(truncatedSwf3ActionRejected,
                  "Truncated SWF 3 GotoFrame payload was accepted");
            const QVector<QByteArray> pushValues{
                QByteArray::fromHex("006100"),
                QByteArray::fromHex("010000803f"),
                QByteArray::fromHex("02"),
                QByteArray::fromHex("03"),
                QByteArray::fromHex("0400"),
                QByteArray::fromHex("0501"),
                QByteArray::fromHex("060000f83f00000000"),
                QByteArray::fromHex("072a000000")};
            for (const auto &pushPayload : pushValues) {
                QByteArray encodedPush = QByteArray::fromHex("96") +
                                         QByteArray(1, char(pushPayload.size())) +
                                         QByteArray(1, char(pushPayload.size() >> 8)) +
                                         pushPayload + QByteArray::fromHex("06");
                const auto decodedPush = nsr::Movie::decodeActionRecords(encodedPush, 5);
                nsr::AvmSession pushProbe;
                check(decodedPush.size() == 2 && decodedPush[0].opcode == 0x96 &&
                          decodedPush[0].payload == pushPayload &&
                          decodedPush[1].opcode == 0x06 &&
                          decodedPush[1].offset == pushPayload.size() + 3 &&
                          pushProbe.executeActionRecords({decodedPush[0]}),
                      "AVM1 ActionPush subtype width or following-record boundary was wrong");
            }
            const auto pushType0Swf3 = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("96030000610006"), 3);
            const auto pushType0Swf4 = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("96030000610006"), 4);
            nsr::AvmSession pushVersion3Probe;
            nsr::AvmSession pushVersion4Probe;
            check(pushType0Swf3.size() == 2 && pushType0Swf3[0].swfVersion == 3 &&
                      pushType0Swf3[1].offset == 6 &&
                      pushVersion3Probe.executeActionRecords({pushType0Swf3[0]}) &&
                      pushType0Swf4.size() == 2 && pushType0Swf4[0].swfVersion == 4 &&
                      pushVersion4Probe.executeActionRecords({pushType0Swf4[0]}),
                  "Ruffle-compatible ActionPush rejected a known type-0 value in SWF 3");
            const auto pushNullSwf4 = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("9601000206"), 4);
            const auto pushNullSwf5 = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("9601000206"), 5);
            nsr::AvmSession pushNullSwf4Probe;
            nsr::AvmSession pushNullSwf5Probe;
            check(pushNullSwf4.size() == 2 && pushNullSwf4[0].available &&
                      pushNullSwf4[0].validation == nsr::Avm1RecordValidation::Valid &&
                      pushNullSwf4[1].offset == 4,
                  "Ruffle-compatible ActionPush rejected a known null operand in SWF 4");
            check(pushNullSwf4Probe.executeActionRecords({pushNullSwf4[0]}),
                  "SWF4 ActionPush failed to execute its known null operand");
            check(pushNullSwf5.size() == 2 && pushNullSwf5[0].swfVersion == 5 &&
                      pushNullSwf5Probe.executeActionRecords({pushNullSwf5[0]}),
                  "SWF5 ActionPush failed to execute its known null operand");
            const nsr::ActionRecord withNestedPush{
                0x94, QByteArray::fromHex("040096010002"), 0, 4};
            const nsr::ActionRecord withNestedPushSwf5{
                0x94, QByteArray::fromHex("040096010002"), 0, 5};
            std::vector<nsr::AvmValue> withScopeSwf4{
                std::make_shared<nsr::AvmObject>()};
            std::vector<nsr::AvmValue> withScopeSwf5{
                std::make_shared<nsr::AvmObject>()};
            nsr::AvmSession withPushSwf4Probe;
            nsr::AvmSession withPushSwf5Probe;
            check(withPushSwf4Probe.executeActionRecords({withNestedPush}, {}, {},
                                                         &withScopeSwf4) &&
                      withPushSwf5Probe.executeActionRecords({withNestedPushSwf5}, {}, {},
                                                              &withScopeSwf5),
                  "Nested ActionWith rejected a known Push value by SWF version");
            QByteArray constantPoolPayload = QByteArray::fromHex("0101");
            for (int index = 0; index < 257; ++index)
                constantPoolPayload += QByteArrayLiteral("poolValue\0");
            const QByteArray constantPushPayload = QByteArray::fromHex("0800090001");
            QByteArray constantPushStream;
            constantPushStream.append(char(0x88));
            constantPushStream.append(char(constantPoolPayload.size()));
            constantPushStream.append(char(constantPoolPayload.size() >> 8));
            constantPushStream += constantPoolPayload;
            constantPushStream += QByteArray::fromHex("960500");
            constantPushStream += constantPushPayload;
            constantPushStream += QByteArray::fromHex("06");
            const auto constantPushRecords =
                nsr::Movie::decodeActionRecords(constantPushStream, 5);
            nsr::AvmSession constantPushProbe;
            std::vector<nsr::AvmValue> pushedConstantValues;
            std::vector<nsr::AvmValue> decodedConstantPool;
            check(constantPushRecords.size() == 3 &&
                      constantPushRecords[0].opcode == 0x88 &&
                      constantPushRecords[1].opcode == 0x96 &&
                      constantPushRecords[1].payload == constantPushPayload &&
                      constantPushRecords[2].opcode == 0x06 &&
                      constantPushRecords[2].offset == 2583 &&
                      constantPushProbe.executeActionRecords(
                          {constantPushRecords[0], constantPushRecords[1]}, {}, {},
                          &pushedConstantValues, nullptr, &decodedConstantPool) &&
                      decodedConstantPool.size() == 257 &&
                      std::all_of(decodedConstantPool.cbegin(), decodedConstantPool.cend(),
                                  [](const nsr::AvmValue &value) {
                                      const auto text = std::get_if<QString>(&value);
                                      return text && *text == QStringLiteral("poolValue");
                                  }) &&
                      pushedConstantValues.size() == 2 &&
                      std::all_of(pushedConstantValues.cbegin(), pushedConstantValues.cend(),
                                  [](const nsr::AvmValue &value) {
                                      const auto *string = std::get_if<QString>(&value);
                                      return string && *string == QStringLiteral("poolValue");
                                  }),
                  "ActionPush constant8/constant16 widths shifted the following action");
            const auto replacementPoolRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("88060001006e65770000"), 5);
            check(replacementPoolRecords.size() == 1 &&
                      replacementPoolRecords.front().opcode == 0x88 &&
                      constantPushProbe.executeActionRecords(
                          {replacementPoolRecords.front()}, {}, {}, nullptr, nullptr,
                          &decodedConstantPool) &&
                      decodedConstantPool.size() == 1 &&
                      [&decodedConstantPool] {
                          const auto text = std::get_if<QString>(&decodedConstantPool.front());
                          return text && *text == QStringLiteral("new");
                      }(),
                  "ActionConstantPool did not replace the previous decoded string pool");
            s.open(dir + "/avm1-constant-pool-boundary-demo.swf");
            const auto poolBoundaryRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            nsr::AvmSession validPoolProbe;
            check(s.playable && poolBoundaryRecords.size() == 2 &&
                      poolBoundaryRecords[0].opcode == 0x88 &&
                      poolBoundaryRecords[0].payload.size() == 15 &&
                      poolBoundaryRecords[1].opcode == 0x06 &&
                      poolBoundaryRecords[1].offset == 18 &&
                      validPoolProbe.executeActionRecords({poolBoundaryRecords[0]}),
                  "Counted ActionConstantPool strings shifted or rejected the next action");
            s.open(dir + "/bad-avm1-constant-pool-demo.swf");
            const auto malformedPoolRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            nsr::AvmSession malformedPoolProbe;
            check(malformedPoolRecords.size() == 2 &&
                      malformedPoolRecords[0].opcode == 0x88 &&
                      malformedPoolRecords[1].opcode == 0x06 &&
                      malformedPoolRecords[1].offset == 13 &&
                      !malformedPoolProbe.executeActionRecords(malformedPoolRecords),
                  "Malformed ActionConstantPool count crossed its bounded payload");
            const QVector<QByteArray> truncatedPushValues{
                QByteArray::fromHex("0061"),
                QByteArray::fromHex("01000080"),
                QByteArray::fromHex("04"),
                QByteArray::fromHex("05"),
                QByteArray::fromHex("060000f83f000000"),
                QByteArray::fromHex("072a0000"),
                QByteArray::fromHex("08"),
                QByteArray::fromHex("0900"),
                QByteArray::fromHex("0a")};
            for (const auto &pushPayload : truncatedPushValues) {
                nsr::AvmSession pushProbe;
                check(!pushProbe.executeActionRecords(
                          {nsr::ActionRecord{0x96, pushPayload}}),
                      "Truncated AVM1 ActionPush subtype was accepted");
            }
            const auto unknownPushRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("9602000a0606"), 5);
            nsr::AvmSession unknownPushProbe;
            check(unknownPushRecords.size() == 2 &&
                      unknownPushRecords[0].opcode == 0x96 &&
                      unknownPushRecords[0].payload == QByteArray::fromHex("0a06") &&
                      unknownPushRecords[1].opcode == 0x06 &&
                      unknownPushRecords[1].offset == 5 &&
                      !unknownPushProbe.executeActionRecords(unknownPushRecords),
                  "Unknown ActionPush subtype crossed its bounded payload or continued execution");
            for (const auto flags : {uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3)}) {
                const bool hasSceneBias = flags & 2;
                const QByteArray payload = hasSceneBias
                                               ? QByteArray::fromHex(flags == 2 ? "020700" : "030700")
                                               : QByteArray(1, char(flags));
                QByteArray gotoFrame2Stream = QByteArray::fromHex("9605000701000000");
                gotoFrame2Stream.append(char(0x9f));
                gotoFrame2Stream.append(char(payload.size()));
                gotoFrame2Stream.append(char(0));
                gotoFrame2Stream += payload;
                gotoFrame2Stream += QByteArray::fromHex("06");
                const auto gotoFrame2Records =
                    nsr::Movie::decodeActionRecords(gotoFrame2Stream, 5);
                nsr::AvmSession gotoFrame2Probe;
                check(gotoFrame2Records.size() == 3 &&
                          gotoFrame2Records[1].opcode == 0x9f &&
                          gotoFrame2Records[1].payload == payload &&
                          gotoFrame2Records[2].opcode == 0x06 &&
                          gotoFrame2Records[2].offset == 11 + payload.size() &&
                          gotoFrame2Probe.executeActionRecords(
                              {gotoFrame2Records[0], gotoFrame2Records[1]}),
                      "AVM1 GotoFrame2 flags or conditional scene-bias width was wrong");
            }
            for (const auto payload : {QByteArray::fromHex("02"),
                                       QByteArray::fromHex("010700"),
                                       QByteArray::fromHex("04000000")}) {
                nsr::AvmSession gotoFrame2Probe;
                check(!gotoFrame2Probe.executeActionRecords(
                          {nsr::ActionRecord{0x9f, payload}}),
                      "Malformed AVM1 GotoFrame2 flags/length was accepted");
            }
            const auto records = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("06079902000100"), 3);
            check(records.size() == 3 && records[0].opcode == 6 && records[1].opcode == 7 &&
                      records[2].opcode == 0x99 && records[2].offset == 2,
                  "ActionRecord decoder did not preserve offsets and short actions");
            bool malformed = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("990200"), 4);
            } catch (...) {
                malformed = true;
            }
            check(malformed, "Malformed ActionRecord payload was accepted");
            const auto callRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("9e00000400"));
            check(callRecords.size() == 2 && callRecords[0].opcode == 0x9e &&
                      callRecords[0].payload.isEmpty() && callRecords[1].opcode == 0x04 &&
                      callRecords[1].offset == 3,
                  "Zero-payload ActionCall did not preserve the following action boundary");
            bool malformedCall = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("9e0100040600"));
            } catch (...) {
                malformedCall = true;
            }
            check(malformedCall,
                  "ActionCall accepted a nonzero ActionLength payload");
            const auto functionRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("9b06006600000001003e0600"), 5);
            check(functionRecords.size() == 2 && functionRecords[0].opcode == 0x9b &&
                      functionRecords[0].payload.size() == 7 &&
                      functionRecords[1].opcode == 0x06 && functionRecords[1].offset == 10,
                  "ActionDefineFunction body bytes were not included in its decoded boundary");
            const auto function2Records = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("8e09006600000000000001003e0600"), 7);
            check(function2Records.size() == 2 && function2Records[0].opcode == 0x8e &&
                      function2Records[0].payload.size() == 10 &&
                      function2Records[1].opcode == 0x06 && function2Records[1].offset == 13,
                  "ActionDefineFunction2 body bytes were not included in its decoded boundary");
            const auto parameterizedFunction2Records = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("8e0c006600010001000002780001000604"), 7);
            check(parameterizedFunction2Records.size() == 2 &&
                      parameterizedFunction2Records[0].opcode == 0x8e &&
                      parameterizedFunction2Records[0].payload.size() == 13 &&
                      parameterizedFunction2Records[1].opcode == 0x04 &&
                      parameterizedFunction2Records[1].offset == 16,
                  "ActionDefineFunction2 parameter metadata shifted the body/next-action boundary");
            bool truncatedFunction2ParameterNameRejected = false;
            try {
                s.open(dir + "/bad-avm1-function2-parameter-name-boundary-demo.swf");
                nsr::Movie::decodeActionRecords(
                    s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            } catch (...) {
                truncatedFunction2ParameterNameRejected = true;
            }
            check(truncatedFunction2ParameterNameRejected,
                  "Truncated ActionDefineFunction2 parameter name borrowed the following Play action");
            const auto withRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("94020003000607000400"), 5);
            check(withRecords.size() == 2 && withRecords[0].opcode == 0x94 &&
                      withRecords[0].payload.size() == 5 && withRecords[1].opcode == 0x04 &&
                      withRecords[1].offset == 8,
                  "ActionWith body bytes were not included in its decoded boundary");
            const auto tryRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("8f08000001000000000000060700"), 7);
            check(tryRecords.size() == 2 && tryRecords[0].opcode == 0x8f &&
                      tryRecords[0].payload.size() == 9 && tryRecords[1].opcode == 0x07 &&
                      tryRecords[1].offset == 12,
                  "ActionTry body bytes were not included in its decoded boundary");
            const auto tryRegisterRecords = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("8f080004010000000000000607"), 7);
            check(tryRegisterRecords.size() == 2 && tryRegisterRecords[0].opcode == 0x8f &&
                      tryRegisterRecords[0].payload.size() == 9 &&
                      tryRegisterRecords[1].opcode == 0x07 &&
                      tryRegisterRecords[1].offset == 12,
                  "ActionTry register catch destination shifted its body boundary");
            s.open(dir + "/avm1-try-blocks-boundary-demo.swf");
            const auto allTryBlocksRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            check(allTryBlocksRecords.size() == 2 &&
                      allTryBlocksRecords[0].opcode == 0x8f &&
                      allTryBlocksRecords[0].payload.size() == 14 &&
                      allTryBlocksRecords[1].opcode == 0x06 &&
                      allTryBlocksRecords[1].offset == 17,
                  "ActionTry failed to add try, catch, and finally body sizes");
            s.open(dir + "/avm1-try-reserved-flags-boundary-demo.swf");
            const auto reservedTryFlagRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            check(reservedTryFlagRecords.size() == 2 &&
                      reservedTryFlagRecords[0].opcode == 0x8f &&
                      reservedTryFlagRecords[0].payload.size() == 8 &&
                      reservedTryFlagRecords[1].opcode == 0x06 &&
                      reservedTryFlagRecords[1].offset == 11,
                  "ActionTry reserved flag bits changed metadata width or next-action alignment");
            s.open(dir + "/bad-avm1-try-blocks-truncated-demo.swf");
            bool truncatedCatchFinallyBodyRejected = false;
            try {
                nsr::Movie::decodeActionRecords(s.movie->frameScripts.value(0).front(),
                                                s.movie->swf.version);
            } catch (...) {
                truncatedCatchFinallyBodyRejected = true;
            }
            check(truncatedCatchFinallyBodyRejected,
                  "Truncated ActionTry catch/finally body was accepted");
            bool truncatedFunctionBodyRejected = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("9b06006600000003003e00"), 5);
            } catch (...) {
                truncatedFunctionBodyRejected = true;
            }
            check(truncatedFunctionBodyRejected,
                  "Truncated ActionDefineFunction code body was accepted");
            bool truncatedFunction2BodyRejected = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("8e0900660000000000000100"), 7);
            } catch (...) {
                truncatedFunction2BodyRejected = true;
            }
            check(truncatedFunction2BodyRejected,
                  "Truncated ActionDefineFunction2 code body was accepted");
            for (const auto malformed : {QByteArray::fromHex("8e02006600"),
                                          QByteArray::fromHex("8e070066000100000000")}) {
                bool rejected = false;
                try {
                    nsr::Movie::decodeActionRecords(malformed, 7);
                } catch (...) {
                    rejected = true;
                }
                check(rejected,
                      "Truncated ActionDefineFunction2 parameter-count metadata was accepted");
            }
            bool truncatedWithBodyRejected = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("94020004000600"), 5);
            } catch (...) {
                truncatedWithBodyRejected = true;
            }
            check(truncatedWithBodyRejected,
                  "Truncated ActionWith code body was accepted");
            bool truncatedTryBodyRejected = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("8f08000001000000000000"), 7);
            } catch (...) {
                truncatedTryBodyRejected = true;
            }
            check(truncatedTryBodyRejected,
                  "Truncated ActionTry code body was accepted");
            bool truncatedTryCatchNameRejected = false;
            try {
                s.open(dir + "/bad-avm1-try-catch-name-boundary-demo.swf");
                nsr::Movie::decodeActionRecords(
                    s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            } catch (...) {
                truncatedTryCatchNameRejected = true;
            }
            check(truncatedTryCatchNameRejected,
                  "Truncated ActionTry catch-name borrowed bytes from the following Play action");
            const auto indexedProperties = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("222300"), 4);
            check(indexedProperties.size() == 2 && indexedProperties[0].opcode == 0x22 &&
                      indexedProperties[1].opcode == 0x23 &&
                      indexedProperties[1].offset == 1,
                  "Operandless ActionGetProperty/ActionSetProperty boundaries were decoded incorrectly");
            nsr::AvmSession actionSession;
            actionSession.tick = 3;
            const auto navigation = nsr::Movie::decodeActionRecords(
                QByteArray::fromHex("0604"), 3);
            check(actionSession.executeActionRecords(navigation) && actionSession.tick == 3 &&
                      !actionSession.paused,
                  "Decoded AVM1 navigation actions did not safely execute without a movie");
            const auto reserved = nsr::Movie::decodeActionRecords(QByteArray::fromHex("0100"));
            check(actionSession.executeActionRecords(reserved),
                  "Reserved AVM1 button no-op action aborted input processing");
            check(actionSession.executeActionRecords({
                      nsr::ActionRecord{0x96, QByteArray::fromHex("0701000000")},
                      nsr::ActionRecord{0x83,
                                        QByteArrayLiteral("https://example.invalid\0_blank\0")},
                      nsr::ActionRecord{0x8b, QByteArrayLiteral("_blank\0")},
                      nsr::ActionRecord{0x8a, QByteArrayLiteral("\0\0\0")},
                      nsr::ActionRecord{0x8d, QByteArrayLiteral("\0")}}),
                  "Offline AVM1 navigation/network synchronization actions were rejected");
            s.open(dir + "/avm1-store-register-boundary-demo.swf");
            const auto storeRegisterRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            check(s.playable && storeRegisterRecords.size() == 6 &&
                      storeRegisterRecords[1].opcode == 0x87 &&
                      storeRegisterRecords[1].payload == QByteArray::fromHex("03") &&
                      storeRegisterRecords[1].vmInstruction.opcode ==
                          nsr::VmOpcode::StoreRegister &&
                      storeRegisterRecords[1].vmInstruction.immediate == 3 &&
                      storeRegisterRecords[2].opcode == 0x96 &&
                      storeRegisterRecords[2].offset == 12 &&
                      nsr::avmNumber(s.avm1GlobalProperty("registerValue")) == 42.,
                  "AVM1 StoreRegister operand width or next-action boundary was wrong");
            s.open(dir + "/avm1-bad-store-register-operands-demo.swf");
            const auto badStoreRegisterRecords = nsr::Movie::decodeActionRecords(
                s.movie->frameScripts.value(0).front(), s.movie->swf.version);
            nsr::AvmSession badStoreRegisterProbe;
            check(badStoreRegisterRecords.size() == 2 &&
                      badStoreRegisterRecords[0].opcode == 0x87 &&
                      badStoreRegisterRecords[0].payload.isEmpty() &&
                      badStoreRegisterRecords[1].opcode == 0x06 &&
                      badStoreRegisterRecords[1].offset == 3 &&
                      !badStoreRegisterProbe.executeActionRecords(badStoreRegisterRecords),
                  "Malformed AVM1 StoreRegister operand was accepted or crossed its record");
        }
        s.open(dir + "/text-placeholder-demo.swf");
        const auto textPlaceholderFrame = s.movie->render(0, {650, 550});
        check(!s.movie->textContent.value(30).isEmpty() &&
                  s.movie->textContent.value(30) == "Static Demo" &&
                  !s.movie->warnings.join(" ").contains("Static text rendering") &&
                  !textPlaceholderFrame.isNull() &&
                  textPlaceholderFrame.pixelColor(210, 40) == QColor(24, 34, 52),
              "Static DefineText fallback rendering or diagnostics failed");
        s.open(dir + "/embedded-font-text-demo.swf");
        check(s.movie->fontGlyphPaths.value(50).size() == 1 &&
                  s.movie->fontGlyphCodes.value(50).value(0) == 65 &&
                  s.movie->textColors.value(51) == QColor(20, 40, 60, 255) &&
                  s.movie->textGlyphs.value(51).value(0) == 0 &&
                  s.movie->textFontHeights.value(51) > 0. &&
                  s.movie->textAdvances.value(51).size() == 1 &&
                  s.movie->staticTexts.value(51).runs.size() == 1 &&
                  s.movie->staticTexts.value(51).runs.front().fontHeight == 800 &&
                  s.movie->staticTexts.value(51).runs.front().color == QColor(20, 40, 60, 255) &&
                  !s.movie->buildTextCommands(51).value(0).glyphs.isEmpty() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "DefineText run semantics were not preserved into the render command");
        check(s.movie->fontGlyphEmScales.value(50) == 1024.,
              "DefineFont2 em-square scale was not retained");
        s.open(dir + "/embedded-font-fill0-glyph-demo.swf");
        const auto fill0GlyphPaths = s.movie->fontGlyphPaths.value(68);
        check(fill0GlyphPaths.size() == 1 &&
                  fill0GlyphPaths.front().contains(QPointF(20, 10)) &&
                  !fill0GlyphPaths.front().contains(QPointF(20, 40)),
              "FillStyle0 embedded glyph contour did not retain its filled triangle");
        s.open(dir + "/embedded-font-curved-glyph-demo.swf");
        const auto curvedGlyphPaths = s.movie->fontGlyphPaths.value(61);
        check(curvedGlyphPaths.size() == 1 &&
                  curvedGlyphPaths.front().boundingRect().width() >
                      curvedGlyphPaths.front().boundingRect().height(),
              "DefineFont2 curved-edge X/Y operands were decoded out of order");
        s.open(dir + "/embedded-font-text-demo.swf");
        const auto readableFontCommand = s.movie->buildTextCommands(51).value(0);
        check(!readableFontCommand.glyphs.isEmpty() &&
                  readableFontCommand.glyphs.fillRule() == Qt::WindingFill &&
                  readableFontCommand.glyphs.boundingRect().height() > 20. &&
                  readableFontCommand.glyphs.boundingRect().width() > 0.,
              "DefineText did not render complete embedded outlines at their authored font height");
        s.open(dir + "/embedded-font-default-outline-demo.swf");
        const auto defaultOutlineImage = s.renderFrame({650, 550});
        check(s.movie->buildTextCommands(71).value(0).glyphs.fillRule() == Qt::WindingFill &&
                  defaultOutlineImage.pixelColor(115, 100) == QColor(20, 40, 60) &&
                  defaultOutlineImage.pixelColor(100, 80) == QColor(255, 255, 255),
              "Complete embedded glyph outlines were not used by default");
        s.open(dir + "/embedded-font-edittext-outline-demo.swf");
        const auto outlineEditTextImage = s.renderFrame({650, 550});
        check(s.movie->textFontIds.value(73) == 72 &&
                  s.movie->editableTextInitialValues.value(73) == QStringLiteral("A") &&
                  s.movie->fontGlyphCodes.value(72) == QVector<uint16_t>{65},
              "Embedded-outline EditText fixture did not retain its font and initial value");
        check(outlineEditTextImage.pixelColor(115, 142) == QColor(20, 40, 60) &&
                  outlineEditTextImage.pixelColor(115, 120) == QColor(Qt::white),
              "DefineEditText USE_OUTLINES did not draw the embedded glyph shape");
        s.open(dir + "/embedded-font-moveto-junction-demo.swf");
        const auto junctionCommands = s.movie->buildTextCommands(65);
        s.movie->forcePointSampling = false;
        s.movie->stageQuality->set(nsr::StageQuality::High);
        const auto junctionImage = s.movie->render(0, {650, 550});
        check(s.movie->textContent.value(65) == "A" && junctionCommands.size() == 1,
              "MoveTo-junction fixture did not resolve its authored glyph");
        check(junctionCommands.front().glyphs.contains(QPointF(55, 70)),
              "Ruffle's lower-left junction triangle interior is missing");
        check(!junctionCommands.front().glyphs.contains(QPointF(60, 55)),
              "Glyph contours were spliced across a MoveTo boundary");
        check(junctionImage.pixelColor(55, 70) == QColor(255, 0, 0) &&
                  junctionImage.pixelColor(60, 55) == QColor(0, 0, 0) &&
                  junctionImage.pixelColor(55, 55) == QColor(0, 0, 0),
              "MoveTo-junction glyph raster differs from the pinned software baseline");
        s.movie->stageQuality->set(nsr::StageQuality::Low);
        const auto junctionLowImage = s.movie->render(0, {650, 550});
        check(junctionImage.pixelColor(56, 66) == QColor(64, 0, 0),
              "High stage quality did not resolve the 2x2 edge coverage");
        check(junctionLowImage.pixelColor(56, 66) == QColor(0, 0, 0),
              "Low stage quality did not retain one-sample edge coverage");
        s.movie->stageQuality->set(nsr::StageQuality::High8x8);
        const auto junctionEightImage = s.movie->render(0, {650, 550});
        s.movie->stageQuality->set(nsr::StageQuality::High8x8Linear);
        const auto junctionEightLinearImage = s.movie->render(0, {650, 550});
        check(junctionEightImage != junctionEightLinearImage &&
                  junctionEightLinearImage.pixelColor(56, 66).red() >
                      junctionEightImage.pixelColor(56, 66).red(),
              "Linear StageQuality must resolve fractional coverage in linear light");
        const QSize junctionHighDensitySize(
            qRound(s.movie->swf.width * 1.5), qRound(s.movie->swf.height * 1.5));
        s.movie->stageQuality->set(nsr::StageQuality::High);
        const auto junctionHighDensityHigh = s.movie->render(0, junctionHighDensitySize);
        s.movie->stageQuality->set(nsr::StageQuality::High16x16);
        const auto junctionHighDensity16 = s.movie->render(0, junctionHighDensitySize);
        check(junctionHighDensityHigh != junctionHighDensity16,
              "High-DPI rendering must preserve the selected 16x StageQuality sample count");
        s.movie->stageQuality->set(nsr::StageQuality::High);
        s.open(dir + "/embedded-font-text2-demo.swf");
        check(s.movie->textColors.value(56) == QColor(30, 50, 70, 128) &&
                  s.movie->textGlyphs.value(56).value(0) == 0,
              "DefineText2 RGBA color or following glyph data was misdecoded");
        s.open(dir + "/embedded-font-canonical-offset-demo.swf");
        check(s.movie->fontGlyphPaths.value(57).size() == 1 &&
                  s.movie->fontGlyphCodes.value(57).value(0) == 65 &&
                  s.movie->textGlyphs.value(58).value(0) == 0,
              "Narrow DefineFont2 CodeTableOffset width or glyph offsets were misdecoded");
        s.open(dir + "/embedded-font-wide-demo.swf");
        check(s.movie->fontGlyphPaths.value(52).size() == 2 &&
                  s.movie->fontGlyphCodes.value(52).value(0) == 65 &&
                  s.movie->fontGlyphCodes.value(52).value(1) == 66 &&
                  s.movie->textGlyphs.value(53).size() == 2 &&
                  s.movie->textGlyphs.value(53).value(1) == 1 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Wide DefineFont2 tables or multi-glyph DefineText mapping failed");
        s.open(dir + "/embedded-font-legacy-demo.swf");
        check(s.movie->fontGlyphPaths.value(60).size() == 1 &&
                  s.movie->fontGlyphCodes.value(60).value(0) == 65 &&
                  s.movie->textGlyphs.value(61).value(0) == 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Legacy DefineFont glyph outline mapping failed");
        s.open(dir + "/embedded-font-info2-demo.swf");
        check(s.movie->fontGlyphCodes.value(60) == QVector<uint16_t>{65} &&
                  s.movie->fontNames.value(60) == QStringLiteral("Embedded"),
              "DefineFontInfo2 language code shifted its wide code table");
        s.open(dir + "/embedded-font-late-definition-demo.swf");
        check(s.movie->fontGlyphCodes.value(50).value(0) == 65 &&
                  s.movie->textContent.value(51) == "A" &&
                  !s.movie->textContent.value(51).contains(QChar(0x25a1)) &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "DefineText preceding its embedded font was not resolved after parsing");
        s.open(dir + "/text-truncated-fallback-demo.swf");
        check(s.playable && !s.movie->render(0, {650, 550}).isNull(),
              "Truncated DefineText did not use bounded fallback rendering");
        s.open(dir + "/embedded-font-alternate-offset-demo.swf");
        check(s.movie->fontGlyphPaths.value(54).size() == 1 &&
                  !s.movie->fontGlyphPaths.value(54).value(0).isEmpty() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Alternate DefineFont2 glyph offset convention was not recovered");
        s.open(dir + "/embedded-font-malformed-demo.swf");
        check(!s.playable && s.paused && s.movie->warnings.join(" ").contains("invalid DefineFont offset"),
              "Malformed DefineFont offset table was not diagnosed safely");
        s.open(dir + "/embedded-font-missing-glyph-demo.swf");
        check(s.movie->textGlyphs.value(63).value(0) == 1 &&
                  s.movie->textContent.value(63).contains(QChar(0x25a1)) &&
                  s.movie->fontGlyphPaths.value(50).value(1).isEmpty() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Missing embedded font glyph did not use text fallback safely");
        s.open(dir + "/edit-text-demo.swf");
        check(s.movie->textContent.value(31) == "This is a Test" &&
                  !s.movie->warnings.join(" ").contains("EditText rendering"),
              "Editable text fixture content was not extracted");
        check(s.movie->editableTextAtPoint(0, {110, 110}, {650, 550}) == 31,
              "Editable text bounds were not available for hit testing");
        s.open(dir + "/edit-text-variable-demo.swf");
        s.advance(30.0 / (s.movie->swf.fps * s.speed));
        const auto boundEditTextImage = s.renderFrame({650, 550});
        int boundEditTextGlyphPixels = 0;
        for (int y = 100; y < 120; ++y) {
            for (int x = 100; x < 150; ++x) {
                const auto pixel = boundEditTextImage.pixelColor(x, y);
                if (pixel.red() > 80 && pixel.green() > 70 && pixel.blue() > 100 &&
                    pixel.blue() > pixel.red() + 15)
                    ++boundEditTextGlyphPixels;
            }
        }
        const auto boundScore = s.avm1GlobalProperty("score");
        check(s.movie->editableTextVariables.value(38) == "score" &&
                  std::get_if<double>(&boundScore) && std::get<double>(boundScore) == 42.,
              "DefineEditText VariableName did not bind to its AVM1 timeline variable");
        check(boundEditTextGlyphPixels >= 4,
              "AVM1 variable value was not rendered into its bound EditText field");
        int instanceNameEditTextGlyphPixels = 0;
        for (int y = 100; y < 120; ++y) {
            for (int x = 150; x < 200; ++x) {
                const auto pixel = boundEditTextImage.pixelColor(x, y);
                if (pixel.red() > 80 && pixel.green() > 70 && pixel.blue() > 100 &&
                    pixel.blue() > pixel.red() + 15)
                    ++instanceNameEditTextGlyphPixels;
            }
        }
        check(s.movie->editableTextVariables.value(52) == "name" &&
                  instanceNameEditTextGlyphPixels == 0,
              "AVM1 EditText treated its owning clip's instance name as a script variable");
        const auto originalEditTextResolution = s.resolution;
        s.resolution = nsr::workerViewportForScale({800, 500}, nsr::workerDefaultScaleFactor);
        const auto fieldStage = QRectF(s.movie->swf.x, s.movie->swf.y,
                                       s.movie->swf.width, s.movie->swf.height);
        const auto fieldScale = std::min(s.resolution.width() / fieldStage.width(),
                                         s.resolution.height() / fieldStage.height());
        const QPointF fieldOffset(
            (s.resolution.width() - fieldStage.width() * fieldScale) / 2.,
            (s.resolution.height() - fieldStage.height() * fieldScale) / 2.);
        const QPointF fieldClick(
            fieldOffset.x() + (160. - fieldStage.left()) * fieldScale,
            fieldOffset.y() + (110. - fieldStage.top()) * fieldScale);
        s.resume();
        s.enqueueInput({"mouse", fieldClick.x(), fieldClick.y(), true});
        s.advance(0.);
        check(s.movie->editableTextTargetId() == 52,
              "Resized viewport click did not focus an EditText nested in a clip");
        const auto editTextRootValue = s.avm1GlobalProperty("_root");
        const auto editTextRoot = std::get_if<nsr::AvmObjectPtr>(&editTextRootValue);
        const auto mainValue = editTextRoot && *editTextRoot
                                   ? (*editTextRoot)->get("main") : nsr::AvmValue{};
        const auto mainClip = std::get_if<nsr::AvmObjectPtr>(&mainValue);
        s.enqueueInput({"text:Akadine", 0, 0, true});
        s.advance(0.);
        check(s.movie->textContent.value(52) == "Akadine" && mainClip && *mainClip &&
                  (*mainClip)->hasAvm1Property("name") &&
                  nsr::avmString((*mainClip)->getAvm1Property("name")) == "Akadine",
              "Typed nested EditText content was not written to its AVM1 variable scope");
        s.resolution = originalEditTextResolution;
        s.open(dir + "/avm1-button-state-edittext-variable-demo.swf");
        const auto buttonEditTextImage = s.renderFrame({650, 550});
        int buttonEditTextGlyphPixels = 0;
        for (int y = 100; y < 140; ++y) {
            for (int x = 100; x < 300; ++x) {
                if (buttonEditTextImage.pixelColor(x, y).value() < 180)
                    ++buttonEditTextGlyphPixels;
            }
        }
        check(s.movie->editableTextVariables.value(150) == "caption" &&
                  buttonEditTextGlyphPixels >= 4,
              "AVM1 clip variable was not rendered by an EditText nested in a button state");
        s.open(dir + "/edit-text-initial-variable-demo.swf");
        const auto initialEditTextRootState = s.debugScalarState();
        s.advance(1.01 / (s.movie->swf.fps * s.speed));
        const auto emptiedEditTextRootState = s.debugScalarState();
        check(s.movie->editableTextInitialValues.value(40) == "mmmmmmmmmm" &&
                  initialEditTextRootState.value(QStringLiteral("avm1.clip._root.x")).toDouble() ==
                      10. &&
                  emptiedEditTextRootState.value(QStringLiteral("avm1.clip._root.y")).toDouble() ==
                      0.,
              "DefineEditText InitialText did not seed an absent AVM1 variable at instantiation");
        s.open(dir + "/edit-text-fit-variable-demo.swf");
        const auto fittedEditTextImage = s.renderFrame({650, 550});
        int fittedFinalDigitPixels = 0;
        for (int y = 100; y < 140; ++y) {
            for (int x = 130; x < 144; ++x) {
                const auto pixel = fittedEditTextImage.pixelColor(x, y);
                if (pixel.red() > 80 && pixel.green() > 70 && pixel.blue() > 100 &&
                    pixel.blue() > pixel.red() + 15)
                    ++fittedFinalDigitPixels;
            }
        }
        const auto fittedTime = s.avm1GlobalProperty("time");
        check(s.playable && s.movie->editableTextVariables.value(39) == "time" &&
                  std::get_if<double>(&fittedTime) && std::get<double>(fittedTime) == 119. &&
                  fittedFinalDigitPixels >= 4,
              "AVM1 EditText clipped the final digit instead of fitting its fallback glyphs");
        s.open(dir + "/edit-text-border-demo.swf");
        const auto borderedEditText = s.movie->render(0, {650, 550});
        check(s.movie->editableTextBorders.value(37),
              "DefineEditText Border flag 0x0800 was not retained");
        check(borderedEditText.pixelColor(110, 110) == QColor(Qt::white),
              "Bordered EditText white background was not rendered at its bounds");
        check(borderedEditText.pixelColor(100, 110).value() < 240,
              "Bordered EditText black border was not rendered at its bounds");
        s.open(dir + "/edittext-bg-demo.swf");
        check(s.movie->editableTextVariables.value(5) == "plain" &&
                  !s.movie->editableTextBorders.value(5) &&
                  s.movie->editableTextBorders.value(6) &&
                  s.movie->editableTextBorders.value(7) &&
                  s.movie->textColors.value(6) == QColor(0, 255, 0, 255) &&
                  s.movie->textColors.value(7) == QColor(255, 0, 0, 255),
              "DefineEditText border flags and text colors were not preserved per field");
        const auto borderedFields = s.movie->render(0, {650, 550});
        check(borderedFields.pixelColor(150, 50) == QColor(0, 0, 0) &&
                  borderedFields.pixelColor(215, 50) == QColor(0, 0, 0) &&
                  borderedFields.pixelColor(180, 25) == QColor(0, 0, 0) &&
                  borderedFields.pixelColor(180, 75) == QColor(0, 0, 0),
              "Bordered EditText outline did not cover the snapped bounds edges inclusively");
        check(borderedFields.pixelColor(149, 50) == QColor(255, 255, 255) &&
                  borderedFields.pixelColor(216, 50) == QColor(255, 255, 255) &&
                  borderedFields.pixelColor(151, 50) != QColor(0, 0, 0) &&
                  borderedFields.pixelColor(180, 26) != QColor(0, 0, 0) &&
                  borderedFields.pixelColor(180, 74) != QColor(0, 0, 0),
              "Bordered EditText outline was thicker than the reference's one-device-pixel ring");
        s.open(dir + "/edit-text-layout-demo.swf");
        const auto layout = s.movie->editableTextLayouts.value(39);
        const auto laidOutText = s.movie->render(0, {650, 550});
        int textMinX = laidOutText.width();
        int textMaxX = -1;
        int textMinY = laidOutText.height();
        int textMaxY = -1;
        for (int y = 100; y < 120; ++y) {
            for (int x = 100; x < 150; ++x) {
                const auto pixel = laidOutText.pixelColor(x, y);
                if (pixel.red() > 180 && pixel.green() < 80 && pixel.blue() < 80) {
                    textMinX = std::min(textMinX, x);
                    textMaxX = std::max(textMaxX, x);
                    textMinY = std::min(textMinY, y);
                    textMaxY = std::max(textMaxY, y);
                }
            }
        }
        check(layout.alignment == 2 && layout.leftMargin == 40 &&
                  layout.rightMargin == 20 && layout.indent == -20 &&
                  layout.leading == -40,
              "DefineEditText alignment, margins, or signed layout fields were not retained");
        check(textMaxX >= textMinX && textMaxY >= textMinY && textMinX >= 118 &&
                  textMaxX <= 132 && textMinY >= 100 && textMaxY < 120,
              "DefineEditText value ignored its centered bounds or escaped its field clip");
        s.open(dir + "/edit-text-demo.swf");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.0);
        // One host key spelling for both engines: `src/input.cpp` and the reference
        // worker's `probe_key_descriptor` decode a one-character payload as a TYPED
        // character before any numeric payload, so a control key is only portable as
        // its named token (`key:8` is a typed `8`, `key:13` answers no code at all).
        s.enqueueInput({"key:!", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "This is a Test!",
              "Editable text did not accept printable focused input");
        s.enqueueInput({"key:BACKSPACE", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "This is a Test",
              "Editable text backspace did not update content");
        s.enqueueInput({"key:LEFT", 0, 0, true});
        s.enqueueInput({"key:BACKSPACE", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "This is a Tet",
              "Editable text cursor navigation did not affect backspace");
        s.enqueueInput({"key:END", 0, 0, true});
        s.enqueueInput({"key:INSERT", 0, 0, true});
        s.enqueueInput({"key:!", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "This is a Tet!",
              "Editable text insert mode did not overwrite at the cursor");
        s.enqueueInput({"key:HOME", 0, 0, true});
        s.enqueueInput({"key:RIGHT", 0, 0, true, 0x02000000});
        s.enqueueInput({"key:Y", 0, 0, true});
        s.advance(0.0);
        const auto shiftedEditText = s.movie->textContent.value(31);
        check(shiftedEditText == "Yhis is a Tet!",
              qPrintable(QStringLiteral("Editable text Shift selection did not replace the "
                                         "selected range: %1")
                             .arg(shiftedEditText)));
        s.enqueueInput({"key:A", 0, 0, true, 0x04000000});
        s.enqueueInput({"key:X", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "X",
              "Editable text select-all replacement did not update content");
        s.enqueueInput({"key:RETURN", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31).isEmpty(),
              "Editable text Enter did not submit and clear the field");
        check(s.movie->takeEditableSubmission() == "X",
              "Editable text submission was not retained for runtime consumers");
        s.open(dir + "/edit-text-demo.swf");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.enqueueInput({"text:é界", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "This is a Testé界",
              "Editable text payload input did not preserve Unicode content");
        s.open(dir + "/edit-text-multiline-demo.swf");
        check(s.movie->editableTextMultiline.value(32),
              "Multiline DefineEditText flag was not decoded");
        s.resume();
        s.movie->setEditableTextTarget(32);
        check(s.movie->applyEditableKey(13), "Multiline DefineEditText rejected Enter");
        check(s.movie->textContent.value(32) == "Line\n",
              "Multiline DefineEditText did not insert a newline on Enter");
        s.open(dir + "/edit-text-word-wrap-demo.swf");
        const auto wrappedEditText = s.movie->render(0, {650, 550});
        int wrappedLowerLinePixels = 0;
        for (int y = 64; y < 110; ++y) {
            for (int x = 70; x < 300; ++x) {
                const auto pixel = wrappedEditText.pixelColor(x, y);
                if (pixel.red() > 180 && pixel.green() > 100 && pixel.green() < 240 &&
                    pixel.blue() < 90)
                    ++wrappedLowerLinePixels;
            }
        }
        check(s.movie->editableTextWordWrap.value(82) &&
                  s.movie->editableTextMultiline.value(82) &&
                  s.movie->textContent.value(82).contains(QLatin1Char('\r')) &&
                  wrappedLowerLinePixels >= 20,
              "Word-wrapped EditText did not split CR-delimited text into visible rows");
        s.open(dir + "/edit-text-focus-demo.swf");
        s.resume();
        s.movie->setEditableTextTarget(33);
        s.enqueueInput({"key:TAB", 0, 0, true});
        s.advance(0.0);
        check(s.movie->editableTextTargetId() == 34,
              "Tab did not advance editable focus in placement order");
        s.enqueueInput({"key:TAB", 0, 0, true, 0x02000000});
        s.advance(0.0);
        check(s.movie->editableTextTargetId() == 33,
              "Shift+Tab did not reverse editable focus");
        s.enqueueInput({"key:X", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(33) == "FirstX",
              "Keyboard input did not follow the focused editable field");
        s.open(dir + "/edit-text-flags-demo.swf");
        check(s.movie->editableTextPassword.value(35) && s.movie->editableTextReadOnly.value(36) &&
                  s.movie->editableTextMaxLength.value(36) == 3 &&
                  s.movie->textColors.value(36) == QColor(1, 2, 3, 4) &&
                  s.movie->textFontIds.value(36) == 50 &&
                  s.movie->textFontHeights.value(36) == 12. &&
                  s.movie->editableTextDisplayValue(35).count(QChar(0x2022)) == 6,
              "DefineEditText font/color/max-length/password/read-only fields were not decoded in order");
        s.movie->setEditableTextTarget(36);
        check(!s.movie->applyEditableText("X"), "Read-only EditText accepted text input");
        s.movie->setEditableTextTarget(35);
        check(s.movie->applyEditableText("X"), "Password EditText rejected text input");
        check(s.movie->editableTextDisplayValue(35).count(QChar(0x2022)) == 7,
              "Password EditText display value was not masked");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Password EditText fixture did not render");
        s.open(dir + "/event-display-demo.swf");
        check(s.movie->buttonActionRecords.value(40).size() == 1 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Event display fixture was not parsed or rendered");
        s.open(dir + "/input-clip-event-demo.swf");
        const auto initialClipCounter = s.avm1GlobalProperty("clipCounter");
        check(s.movie->clipActionSets.value(1).size() == 4 &&
                  std::get_if<double>(&initialClipCounter) &&
                  std::get<double>(initialClipCounter) == 0. &&
                  !s.movie->warnings.join(" ").contains("condition filtering is not implemented"),
              "Input ClipAction fixture was not parsed");
        s.resume();
        s.enqueueInput({"key:A", 0, 0, true});
        s.advance(0.0);
        const auto clipDownOnce = s.avm1GlobalProperty("clipCounter");
        check(std::get_if<double>(&clipDownOnce) && std::get<double>(clipDownOnce) == 2. &&
                  s.takeInput().empty(),
              "Queued keyboard input did not execute repeated SWF ClipActions");
        s.enqueueInput({"key:A", 0, 0, true});
        s.advance(0.0);
        const auto clipDownTwice = s.avm1GlobalProperty("clipCounter");
        check(std::get_if<double>(&clipDownTwice) && std::get<double>(clipDownTwice) == 4.,
              "Repeated keyboard input did not remain deterministic");
        s.enqueueInput({"key:A", 0, 0, false});
        s.advance(0.0);
        const auto clipKeyUp = s.avm1GlobalProperty("clipReleaseCount");
        check(std::get_if<double>(&clipKeyUp) && std::get<double>(clipKeyUp) == 1.,
              "Keyboard release did not execute the SWF key-up action");
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto clipMouseDownOnce = s.avm1GlobalProperty("clipMouseDownCount");
        check(std::get_if<double>(&clipMouseDownOnce) &&
                  std::get<double>(clipMouseDownOnce) == 1.,
              "Initial mouse-down did not execute its ClipAction exactly once");
        s.advance(1.0 / s.movie->swf.fps);
        const auto clipMouseDownAfterFrame = s.avm1GlobalProperty("clipMouseDownCount");
        const auto clipMouseDownAfterFrameCount =
            std::get_if<double>(&clipMouseDownAfterFrame);
        check(clipMouseDownAfterFrameCount,
              "ClipAction counter was not numeric after frame advance");
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto clipMouseDownRepeated = s.avm1GlobalProperty("clipMouseDownCount");
        const auto clipMouseDownRepeatedCount = std::get_if<double>(&clipMouseDownRepeated);
        check(clipMouseDownAfterFrameCount && clipMouseDownRepeatedCount &&
                  *clipMouseDownRepeatedCount == *clipMouseDownAfterFrameCount &&
                  s.takeInput().empty(),
              "Repeated held mouse-down input fired a ClipAction more than once");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto clipMouseDownAfterRelease = s.avm1GlobalProperty("clipMouseDownCount");
        const auto clipMouseDownAfterReleaseCount =
            std::get_if<double>(&clipMouseDownAfterRelease);
        check(clipMouseDownAfterFrameCount && clipMouseDownAfterReleaseCount &&
                  *clipMouseDownAfterReleaseCount == *clipMouseDownAfterFrameCount + 1.,
              "Mouse-down did not fire again after a matching release");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        s.open(dir + "/input-transition-clip-event-demo.swf");
        const auto transitionReleaseInitial = s.avm1GlobalProperty("clipReleaseCount");
        check(s.movie->buttonActionSets.value(24).size() == 1 &&
                  !s.movie->clipActionSets.value(2).isEmpty() &&
                  std::get_if<double>(&transitionReleaseInitial) &&
                  std::get<double>(transitionReleaseInitial) == 0.,
              "Cross-frame input fixture did not initialize both event targets");
        check(s.movie->clipActionsAtPoint(s.tick, QPointF(10, 10), s.resolution).isEmpty(),
              "Cross-frame fixture exposed its future ClipAction before button navigation");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        const auto transitionReleaseCount = s.avm1GlobalProperty("clipReleaseCount");
        check(s.tick == 1, "Button release did not navigate to the next timeline frame");
        check(std::get_if<double>(&transitionReleaseCount) &&
                  std::get<double>(transitionReleaseCount) == 0.,
              "One mouse release activated a MovieClip placed by its Button2 frame navigation");
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        const auto transitionReleaseAgain = s.avm1GlobalProperty("clipReleaseCount");
        check(std::get_if<double>(&transitionReleaseAgain) &&
                  std::get<double>(transitionReleaseAgain) == 1.,
              "A fresh mouse release did not activate the current frame's ClipAction");
        s.open(dir + "/input-late-button-arrival-swf6-demo.swf");
        const auto lateButtonInitialRollOver =
            s.avm1GlobalProperty("lateButtonRollOverCount");
        const auto lateButtonInitialMouseUp =
            s.avm1GlobalProperty("lateButtonMouseUpCount");
        check(s.movie->swf.version == 6 &&
                  std::get_if<double>(&lateButtonInitialRollOver) &&
                  std::get<double>(lateButtonInitialRollOver) == 0. &&
                  std::get_if<double>(&lateButtonInitialMouseUp) &&
                  std::get<double>(lateButtonInitialMouseUp) == 0.,
              "Late Button2 fixture counters did not initialize to zero");
        check(s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 0,
              "Late Button2 fixture exposed its future pointer target too early");
        s.resume();
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        s.advance(1.0 / s.movie->swf.fps);
        const auto lateButtonRollOver = s.avm1GlobalProperty("lateButtonRollOverCount");
        const auto lateButtonMouseUpBeforePress =
            s.avm1GlobalProperty("lateButtonMouseUpCount");
        const auto lateButtonClipTargets =
            s.movie->clipActionsAtPoint(s.tick, QPointF(10, 10), s.resolution);
        check(s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 24 &&
                  s.pointerButtonTarget == 24 &&
                  lateButtonClipTargets.size() == 2 &&
                  std::get_if<double>(&lateButtonRollOver) &&
                  std::get<double>(lateButtonRollOver) == 1. &&
                  std::get_if<double>(&lateButtonMouseUpBeforePress) &&
                  std::get<double>(lateButtonMouseUpBeforePress) == 0.,
              "A stationary pointer did not roll over a Button2 entering on the next frame");
        s.open(dir + "/avm1-button2-late-hover-swf6-demo.swf");
        const auto lateHoverInitial = s.avm1GlobalProperty("lateButtonHoverCount");
        check(s.movie->swf.version == 6 &&
                  s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 0 &&
                  std::get_if<double>(&lateHoverInitial) &&
                  std::get<double>(lateHoverInitial) == 0.,
              "Late Button2 CondAction fixture exposed its future hit target");
        s.resume();
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        const auto lateHoverBeforeFrame = s.avm1GlobalProperty("lateButtonHoverCount");
        check(s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 0 &&
                  s.pointerButtonTarget == 0 &&
                  std::get_if<double>(&lateHoverBeforeFrame) &&
                  std::get<double>(lateHoverBeforeFrame) == 0.,
              "A future Button2 CondAction ran during an earlier pointer move");
        s.advance(1.0 / s.movie->swf.fps);
        const auto lateHoverAfterFrame = s.avm1GlobalProperty("lateButtonHoverCount");
        check(s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 25 &&
                  s.pointerButtonTarget == 25 &&
                  std::get_if<double>(&lateHoverAfterFrame) &&
                  std::get<double>(lateHoverAfterFrame) == 1.,
              "Late Button2 did not run its rollover CondAction when it entered under the pointer");
        s.open(dir + "/input-late-button-arrival-swf6-demo.swf");
        const auto lateButtonInitial = s.avm1GlobalProperty("lateButtonMouseUpCount");
        check(s.movie->swf.version == 6 &&
                  s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 0 &&
                  std::get_if<double>(&lateButtonInitial) &&
                  std::get<double>(lateButtonInitial) == 0.,
              "Late Button2 release fixture did not reset to its initial frame");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        s.advance(1.0 / s.movie->swf.fps);
        check(s.movie->buttonAtPoint(s.tick, QPointF(10, 10), s.resolution) == 24,
              "Button2 did not appear under the held pointer on the next frame");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        const auto lateButtonMouseUp = s.avm1GlobalProperty("lateButtonMouseUpCount");
        check(std::get_if<double>(&lateButtonMouseUp) &&
                  std::get<double>(lateButtonMouseUp) == 1.,
              "A Button2 appearing after mouse-down consumed the new clip's MouseUp event");
        s.open(dir + "/input-transition-clip-event-swf9-demo.swf");
        check(s.movie->swf.version == 9 &&
                  s.movie->buttonActionSets.value(24).size() == 1 &&
                  !s.movie->clipActionSets.value(2).isEmpty(),
              "SWF9 event-propagation fixture was not parsed");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        const auto swf9TransitionReleaseCount = s.avm1GlobalProperty("clipReleaseCount");
        check(s.tick == 1 && std::get_if<double>(&swf9TransitionReleaseCount) &&
                  std::get<double>(swf9TransitionReleaseCount) == 1.,
              "SWF9 Button2 event did not propagate to the next frame's listener");
        s.open(dir + "/clip-event-nested-chain-demo.swf");
        const auto chainInnerInitial = s.avm1GlobalProperty("chainInnerCount");
        const auto chainOuterInitial = s.avm1GlobalProperty("chainOuterCount");
        check(!s.movie->clipActionSets.value(1).isEmpty() &&
                  std::get_if<double>(&chainInnerInitial) &&
                  std::get<double>(chainInnerInitial) == 0. &&
                  std::get_if<double>(&chainOuterInitial) &&
                  std::get<double>(chainOuterInitial) == 0.,
              "Nested ClipAction chain fixture was not parsed");
        const auto chainSets = s.movie->clipActionsAtPoint(s.tick, QPointF(10, 10),
                                                           s.resolution);
        check(chainSets.size() == 2,
              "A pointer edge stopped at the pointer-most clip of a nested chain");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto chainInnerFired = s.avm1GlobalProperty("chainInnerCount");
        const auto chainOuterFired = s.avm1GlobalProperty("chainOuterCount");
        check(std::get_if<double>(&chainInnerFired) &&
                  std::get<double>(chainInnerFired) == 1. &&
                  std::get_if<double>(&chainOuterFired) &&
                  std::get<double>(chainOuterFired) == 1.,
              "One mouse-down fed a nested clip chain to the child but not its ancestor");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto chainInnerAgain = s.avm1GlobalProperty("chainInnerCount");
        const auto chainOuterAgain = s.avm1GlobalProperty("chainOuterCount");
        check(std::get_if<double>(&chainInnerAgain) &&
                  std::get<double>(chainInnerAgain) == 2. &&
                  std::get_if<double>(&chainOuterAgain) &&
                  std::get<double>(chainOuterAgain) == 2.,
              "A held mouse edge consumed a nested clip chain twice for one object");
        s.open(dir + "/clip-event-nested-chain-swf5-demo.swf");
        const auto chainV5InnerInitial = s.avm1GlobalProperty("chainInnerCount");
        const auto chainV5OuterInitial = s.avm1GlobalProperty("chainOuterCount");
        check(!s.movie->clipActionSets.value(1).isEmpty() &&
                  std::get_if<double>(&chainV5InnerInitial) &&
                  std::get<double>(chainV5InnerInitial) == 0. &&
                  std::get_if<double>(&chainV5OuterInitial) &&
                  std::get<double>(chainV5OuterInitial) == 0.,
              "Legacy-width nested ClipAction chain fixture was not parsed");
        check(s.movie->clipActionsAtPoint(s.tick, QPointF(10, 10), s.resolution).size() == 2,
              "A SWF 5 pointer edge stopped at the pointer-most clip of a nested chain");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto chainV5InnerFired = s.avm1GlobalProperty("chainInnerCount");
        const auto chainV5OuterFired = s.avm1GlobalProperty("chainOuterCount");
        check(std::get_if<double>(&chainV5InnerFired) &&
                  std::get<double>(chainV5InnerFired) == 1. &&
                  std::get_if<double>(&chainV5OuterFired) &&
                  std::get<double>(chainV5OuterFired) == 1.,
              "A SWF 5 mouse-down did not reach both clips of the placement chain");
        s.open(dir + "/clip-event-swf6-flag-bits-demo.swf");
        const auto v6PressInitial = s.avm1GlobalProperty("v6PressCount");
        const auto v6ReleaseInitial = s.avm1GlobalProperty("v6ReleaseCount");
        const auto v6RollOverInitial = s.avm1GlobalProperty("v6RollOverCount");
        check(s.movie->swf.version == 6 && s.movie->clipActionSets.value(1).size() == 3 &&
                  std::get_if<double>(&v6PressInitial) &&
                  std::get<double>(v6PressInitial) == 0. &&
                  std::get_if<double>(&v6ReleaseInitial) &&
                  std::get<double>(v6ReleaseInitial) == 0. &&
                  std::get_if<double>(&v6RollOverInitial) &&
                  std::get<double>(v6RollOverInitial) == 0.,
              "SWF 6 clip-event flag fixture was not parsed");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto v6PressFired = s.avm1GlobalProperty("v6PressCount");
        const auto v6RollOverOnPress = s.avm1GlobalProperty("v6RollOverCount");
        check(std::get_if<double>(&v6PressFired) && std::get<double>(v6PressFired) == 1. &&
                  std::get_if<double>(&v6RollOverOnPress) &&
                  std::get<double>(v6RollOverOnPress) == 0.,
              "A mouse-down ran the ClipEventRollOver handler instead of ClipEventPress");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        const auto v6ReleaseFired = s.avm1GlobalProperty("v6ReleaseCount");
        check(std::get_if<double>(&v6ReleaseFired) &&
                  std::get<double>(v6ReleaseFired) == 1.,
              "A mouse release did not run the ClipEventRelease handler");
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto v6PressAgain = s.avm1GlobalProperty("v6PressCount");
        check(std::get_if<double>(&v6PressAgain) && std::get<double>(v6PressAgain) == 2.,
              "A press after the SWF 6 release did not run ClipEventPress again");
        s.enqueueInput({"mousemove", 20, 20, false});
        s.advance(0.0);
        const auto v6RollOverOnMoveIn = s.avm1GlobalProperty("v6RollOverCount");
        check(std::get_if<double>(&v6RollOverOnMoveIn) &&
                  std::get<double>(v6RollOverOnMoveIn) == 0.,
              "Moving inside an already-over clip fired its ClipEventRollOver handler");
        s.open(dir + "/clip-event-swf6-init-on-load-demo.swf");
        const auto v6InitAtLoad = s.avm1GlobalProperty("v6InitCount");
        const auto v6RollOutAtLoad = s.avm1GlobalProperty("v6RollOutCount");
        check(s.movie->swf.version == 6 && s.movie->clipActionSets.value(1).size() == 2,
              "The SWF 6 initialize/rollout clip-event fixture was not parsed");
        check(std::get_if<double>(&v6InitAtLoad) &&
                  std::get<double>(v6InitAtLoad) == 1.,
              "Movie load did not run the ClipEventInitialize handler");
        check(std::get_if<double>(&v6RollOutAtLoad) &&
                  std::get<double>(v6RollOutAtLoad) == 0.,
              "Movie load ran a ClipEventRollOut handler");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        const auto v6InitAfterPress = s.avm1GlobalProperty("v6InitCount");
        const auto v6RollOutAfterPress = s.avm1GlobalProperty("v6RollOutCount");
        check(std::get_if<double>(&v6InitAfterPress) &&
                  std::get<double>(v6InitAfterPress) == 1. &&
                  std::get_if<double>(&v6RollOutAfterPress) &&
                  std::get<double>(v6RollOutAfterPress) == 0.,
              "A press edge re-ran the ClipEventInitialize handler or ran ClipEventRollOut");
        s.open(dir + "/avm1-drag-press-release-outside-swf6-demo.swf");
        const auto releaseOutsideParsed = s.avm1GlobalProperty("v6ReleaseOutsideCount");
        check(s.movie->swf.version == 6 && s.movie->clipActionSets.value(1).size() == 3 &&
                  !std::get_if<double>(&releaseOutsideParsed),
              "The SWF 6 press/release-outside drag fixture was not parsed");
        s.resume();
        s.enqueueInput({"mousemove", 110, 110, false});
        s.advance(0.);
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        const auto pressOutsideFired = s.avm1GlobalProperty("v6PressCount");
        check(std::get_if<double>(&pressOutsideFired) &&
                  std::get<double>(pressOutsideFired) == 1. &&
                  nsr::avmTruthy(s.avm1GlobalProperty("dragStarted")) &&
                  dragPosition() == QPointF(100., 100.),
              "A press over a ClipAction placement did not run ClipEventPress and StartDrag");
        s.enqueueInput({"mousemove", 300, 110, false});
        s.advance(0.);
        check(dragPosition() == QPointF(200., 100.),
              "A constrained StartDrag did not stop the instance at its pixel bounds");
        s.enqueueInput({"mouse", 300, 110, false});
        s.advance(0.);
        const auto releaseOutsideFired = s.avm1GlobalProperty("v6ReleaseOutsideCount");
        const auto releaseInsideFired = s.avm1GlobalProperty("v6ReleaseCount");
        check(std::get_if<double>(&releaseOutsideFired) &&
                  std::get<double>(releaseOutsideFired) == 1. &&
                  !std::get_if<double>(&releaseInsideFired) &&
                  !nsr::avmTruthy(s.avm1GlobalProperty("dragStarted")) &&
                  dragPosition() == QPointF(200., 100.),
              "A release outside the pressed placement did not answer ClipEventReleaseOutside");
        s.enqueueInput({"mousemove", 350, 350, false});
        s.advance(0.);
        check(dragPosition() == QPointF(200., 100.),
              "ClipEventReleaseOutside left a clamped drag following the pointer");
        // The paired leg: a release while the pointer is still over the placement that
        // answered the press. An unconstrained `startDrag` chases the pointer, so the
        // pointer can never leave the box, and the release has to answer ClipEventRelease
        // 0x800 AT THE DRAGGED PLACEMENT. A hit test that only sees the authored placement
        // matrix answers no target there, so the leg that carries EndDrag never runs and
        // the instance keeps chasing the pointer after the button came up
        // (docs/swf-spec-19.txt:1342-1376 names both legs; the reference keeps the object
        // it recorded at press, core/src/player.rs:1785 `released_inside`, and re-hit-tests
        // the display list with bound placement matrices). The fixture's release handler is
        // only EndDrag, so `dragStarted` stays set and only the position freezing proves
        // the leg ran.
        s.open(dir + "/avm1-drag-press-release-swf6-demo.swf");
        const auto pressInsideParsed = s.avm1GlobalProperty("dragStarted");
        check(s.movie->swf.version == 6 && s.movie->clipActionSets.value(1).size() == 2 &&
                  !std::get_if<double>(&pressInsideParsed),
              "The SWF 6 press/release drag fixture was not parsed");
        s.resume();
        s.enqueueInput({"mousemove", 110, 110, false});
        s.advance(0.);
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.);
        check(nsr::avmTruthy(s.avm1GlobalProperty("dragStarted")) &&
                  dragPosition() == QPointF(100., 100.),
              "A press over an unconstrained StartDrag placement did not begin the drag");
        s.enqueueInput({"mousemove", 200, 110, false});
        s.advance(0.);
        check(dragPosition() == QPointF(190., 100.),
              "An unconstrained StartDrag did not keep chasing the pointer");
        s.enqueueInput({"mouse", 200, 110, false});
        s.advance(0.);
        check(dragPosition() == QPointF(190., 100.),
              "A release still over the dragged placement did not answer ClipEventRelease");
        s.enqueueInput({"mousemove", 400, 400, false});
        s.advance(0.);
        check(dragPosition() == QPointF(190., 100.),
              "ClipEventRelease left the unconstrained drag following the pointer");
        s.open(dir + "/button-input-event-demo.swf");
        check(s.playable && !s.paused && s.movie->buttonActionSets.value(23).size() == 1 &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Button input fixture was not parsed");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        check(s.tick == 1 && s.takeInput().empty(),
              "Queued mouse input did not execute the SWF button action");
        s.open(dir + "/button-nested-parent-scope-demo.swf");
        auto nestedButtonRoot = std::get<nsr::AvmObjectPtr>(s.avm1GlobalProperty("_root"));
        auto nestedButtonHost = std::get<nsr::AvmObjectPtr>(nestedButtonRoot->get("host"));
        check(s.playable && s.movie->swf.version == 3 &&
                  nsr::avmNumber(nestedButtonRoot->get("currentFrame")) == 1. &&
                  nsr::avmNumber(nestedButtonHost->get("currentFrame")) == 1.,
              "Nested Button2 scope fixture did not start on host frame 1");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        check(nsr::avmNumber(nestedButtonRoot->get("currentFrame")) == 1. &&
                  nsr::avmNumber(nestedButtonHost->get("currentFrame")) == 2.,
              "Nested Button2 GotoFrame action did not target its containing sprite");
        s.open(dir + "/avm1-button-label-demo.swf");
        check(s.playable && s.paused && s.pauseReason == nsr::PauseReason::Game,
              "AVM1 Stop fixture did not establish an authored stopped menu");
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        check(s.tick == 1 && !s.paused && s.takeInput().empty(),
              "AVM1 button CallMethod did not navigate to its frame label");
        s.open(dir + "/button2-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(22).isEmpty() &&
                  (s.movie->buttonActionSets.value(22).front().eventFlags & 8u),
              "DefineButton2 condition mask was not decoded");
        s.open(dir + "/button2-key-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(24).isEmpty() &&
                  (s.movie->buttonActionSets.value(24).front().eventFlags & 2u) &&
                  s.movie->buttonActionSets.value(24).front().keyCode == 65 &&
                  s.movie->buttonActionSets.value(24).front().conditionFlags != 0,
              "DefineButton2 key condition mask or key code was not decoded");
        s.resume();
        s.enqueueInput({"key:65", 0, 0, true});
        s.advance(0.0);
        check(s.movie->buttonVisualState(24) == 1,
              "DefineButton2 key press changed the pointer-controlled visual state");
        s.enqueueInput({"key:A", 0, 0, true});
        s.advance(0.0);
        check(s.movie->buttonVisualState(24) == 1,
              "DefineButton2 named key press changed the pointer-controlled visual state");
        s.enqueueInput({"key:65", 0, 0, false});
        s.advance(0.0);
        check(s.movie->buttonVisualState(24) == 1,
              "DefineButton2 key release changed the pointer-controlled visual state");
        s.open(dir + "/avm1-button-keypress-pointer-visual-demo.swf");
        s.resume();
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        const auto pointerVisualUpColor =
            s.movie->render(s.tick, {650, 550}).pixelColor(60, 60);
        check(s.pointerButtonTarget == 0 && s.movie->buttonVisualState(132) == 1,
              "The keyPress visual fixture did not begin with an idle button outside the pointer");
        s.enqueueInput({"key:LEFT", 0, 0, true});
        s.advance(0.0);
        const auto pointerVisualKeyCount = s.avm1GlobalProperty("keyCount");
        check(std::get_if<double>(&pointerVisualKeyCount) &&
                  std::get<double>(pointerVisualKeyCount) == 1.,
              "A keyPress action on the placed button did not run");
        s.enqueueInput({"key:LEFT", 0, 0, true});
        s.advance(0.0);
        const auto repeatedPointerVisualKeyCount = s.avm1GlobalProperty("keyCount");
        check(std::get_if<double>(&repeatedPointerVisualKeyCount) &&
                  std::get<double>(repeatedPointerVisualKeyCount) == 1.,
              "A repeated KeyDown re-fired a keyPress action before KeyUp");
        check(s.pointerButtonTarget == 0 && s.movie->buttonVisualState(132) == 1,
              "A keyboard keyPress changed a pointer-idle button to its Over visual state");
        check(s.movie->render(s.tick, {650, 550}).pixelColor(60, 60) == pointerVisualUpColor,
              "A keyboard keyPress rendered the button's Over artwork while the pointer was outside");
        // Numpad tokens share one fixture with the two code spaces they answer in: the
        // End keyPress condition (button code 4) only traps `key:num1`, the typed-1
        // condition (button code 49) only traps `key:1`, and `Key.isDown` inside each
        // handler answers the legacy space (End 35, typed 1 is 49). The reference's
        // answer is pinned here: a named key's keyPress handler runs on press only,
        // while a printable character's runs on press AND release (its character
        // travels in a TextInput the reference also emits when the key is released),
        // so `onePressCount` reaches 2 and `oneDownNum` re-reads false. `key:num5`
        // has no code at all and must fire neither button.
        s.open(dir + "/avm1-key-numpad-demo.swf");
        check(s.playable && s.movie->buttonActionSets.value(24).size() == 1 &&
                  s.movie->buttonActionSets.value(25).size() == 1 &&
                  s.movie->buttonActionSets.value(24).front().keyCode == 4 &&
                  s.movie->buttonActionSets.value(25).front().keyCode == 49,
              "DefineButton2 numpad keyPress conditions were not decoded as End and typed 1");
        const auto numpadCounter = [&s](const QString &name, double expected) {
            const auto value = s.avm1GlobalProperty(name);
            return std::get_if<double>(&value) && std::get<double>(value) == expected;
        };
        s.resume();
        s.enqueueInput({QStringLiteral("key:num1"), 0, 0, true, 0});
        s.advance(0.0);
        check(numpadCounter("endPressCount", 1.) && numpadCounter("endDownNum", 1.),
              "key:num1 did not answer the End keyPress condition or its legacy code 35");
        s.enqueueInput({QStringLiteral("key:num1"), 0, 0, false, 0});
        s.advance(0.0);
        check(numpadCounter("endPressCount", 1.),
              "a named numpad key's release re-fired its keyPress condition");
        s.enqueueInput({QStringLiteral("key:1"), 0, 0, true, 0});
        s.advance(0.0);
        check(numpadCounter("onePressCount", 1.) && numpadCounter("oneDownNum", 1.) &&
                  numpadCounter("endSeenNum", 0.),
              "key:1 did not answer the typed-1 condition while reporting legacy code 49 only");
        s.enqueueInput({QStringLiteral("key:1"), 0, 0, false, 0});
        s.advance(0.0);
        check(numpadCounter("onePressCount", 2.) && numpadCounter("oneDownNum", 0.),
              "a released printable key did not re-fire its keyPress condition with the key released");
        s.enqueueInput({QStringLiteral("key:num5"), 0, 0, true, 0});
        s.advance(0.0);
        s.enqueueInput({QStringLiteral("key:num5"), 0, 0, false, 0});
        s.advance(0.0);
        check(numpadCounter("endPressCount", 1.) && numpadCounter("onePressCount", 2.),
              "the codeless numpad key num5 fired a keyPress condition");
        s.open(dir + "/button2-rollover-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(25).isEmpty() &&
                  (s.movie->buttonActionSets.value(25).front().eventFlags & 16u),
              "DefineButton2 rollover condition mask was not decoded");
        s.open(dir + "/button2-rollout-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(26).isEmpty() &&
                  (s.movie->buttonActionSets.value(26).front().eventFlags & 32u),
              "DefineButton2 rollout condition mask was not decoded");
        s.open(dir + "/button2-ordered-conditions-demo.swf");
        check(s.movie->buttonActionSets.value(27).size() == 2 &&
                  s.movie->buttonActionSets.value(27)[0].records.front().opcode == 6 &&
                  s.movie->buttonActionSets.value(27)[1].records.front().opcode == 7,
              "DefineButton2 condition record ordering was not preserved");
        s.open(dir + "/button2-state-actions-demo.swf");
        s.resolution = {650, 550};
        check(s.movie->buttonActionSets.value(99).size() == 2 &&
                  (s.movie->buttonActionSets.value(99)[0].eventFlags & 8u) &&
                  (s.movie->buttonActionSets.value(99)[1].eventFlags & 128u) &&
                  s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 99,
              "DefineButton2 state-specific action fixture was not decoded");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.0);
        check(s.tick == 1, "DefineButton2 press action did not advance the timeline");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        check(s.tick == 0, "DefineButton2 release action did not reverse the timeline");
        s.open(dir + "/button2-empty-action-click-demo.swf");
        s.resolution = {650, 550};
        check(s.playable && s.movie->buttonActionSets.value(130).isEmpty(),
              "A Button2 without BUTTONCONDACTION records acquired a recovered action");
        bool emptyButtonInputSafe = false;
        try {
            s.resume();
            for (int click = 0; click < 2; ++click) {
                s.enqueueInput({"mouse", 110, 110, true});
                s.advance(0.0);
                s.enqueueInput({"mouse", 110, 110, false});
                s.advance(0.0);
            }
            emptyButtonInputSafe = true;
        } catch (const std::exception &) {
        }
        check(emptyButtonInputSafe,
              "A Button2 with no action condition crashed when clicked or deselected");
        s.open(dir + "/button2-mixed-key-mouse-condition-demo.swf");
        s.resolution = {650, 550};
        check(s.movie->buttonActionSets.value(129).size() == 1 &&
                  (s.movie->buttonActionSets.value(129).front().eventFlags & 4u) &&
                  s.movie->buttonActionSets.value(129).front().keyCode == 13,
              "DefineButton2 mixed key/mouse condition was not decoded");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.0);
        s.enqueueInput({"mouse", 110, 110, false});
        s.advance(0.0);
        check(s.tick == 1,
              "DefineButton2 mouse release was incorrectly blocked by its key code");
        s.open(dir + "/button2-hover-actions-demo.swf");
        s.resolution = {650, 550};
        check(s.movie->buttonActionSets.value(100).size() == 2 &&
                  (s.movie->buttonActionSets.value(100)[0].eventFlags & 16u) &&
                  (s.movie->buttonActionSets.value(100)[1].eventFlags & 32u) &&
                  s.movie->buttonActionSets.value(100)[0].records.size() == 1 &&
                  s.movie->buttonActionSets.value(100)[0].records.front().opcode == 4 &&
                  s.movie->buttonActionSets.value(100)[1].records.size() == 1 &&
                  s.movie->buttonActionSets.value(100)[1].records.front().opcode == 5 &&
                  s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 100,
              "DefineButton2 rollover/rollout actions were not decoded");
        s.resume();
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        check(s.pointerButtonTarget == 0,
              "DefineButton2 outside move unexpectedly selected a target");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 100,
              "DefineButton2 rollover hit target changed after an outside move");
        s.enqueueInput({"mousemove", 110, 110, false});
        s.advance(0.0);
        check(s.pointerButtonTarget == 100,
              "DefineButton2 rollover did not retain the entered target");
        check(s.tick == 1, "DefineButton2 rollover action did not advance the timeline");
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        check(s.tick == 0, "DefineButton2 rollout action did not reverse the timeline");
        // The reference logs the failed DefineBits tag and keeps loading
        // (tag_utils.rs:86-90), so malformed bitmap/JPEG payloads degrade.
        bool badBitmapLoaded = false;
        try {
            s.open(dir + "/bad-bitmap-demo.swf");
            badBitmapLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(badBitmapLoaded, "Malformed bitmap demo was rejected instead of degraded like the reference");
        bool badJpegLoaded = false;
        try {
            s.open(dir + "/bad-jpeg-demo.swf");
            badJpegLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(badJpegLoaded, "Malformed JPEG demo was rejected instead of degraded like the reference");
        s.open(dir + "/asset-placeholder-demo.swf");
        check(!s.playable && s.paused && s.movie->warnings.join(" ").contains("Tag 48"),
              "Unsupported font/video asset tags were not diagnosed safely");
        // The reference keeps parsing past deep sprite nesting, so the movie
        // loads; NSR still bounds recursion but degrades the over-deep sprite
        // to a warning instead of failing the whole load (tag_utils canon).
        bool deepNestingLoaded = false;
        try {
            s.open(dir + "/deep-nesting-demo.swf");
            deepNestingLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(deepNestingLoaded &&
                  s.movie->warnings.join(" ").contains("Sprite nesting limit exceeded"),
              "Deep nesting demo was rejected or lost its bounded-recursion diagnostic");
        s.open(dir + "/nested-depth-demo.swf");
        check(s.playable && !s.movie->sprites.isEmpty(), "Nested-depth demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Supported nested sprites did not render through all levels");
        s.open(dir + "/replace-depth-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "Replace-depth demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235) &&
                  s.movie->render(1, {650, 550}).pixelColor(110, 110) == QColor(235, 90, 55),
              "Replace-depth demo did not replace the display character");
        s.open(dir + "/placeobject2-replace-keeps-name-demo.swf");
        check(s.playable && s.movie->timeline.frames[1].value(1).id == 2 &&
                  s.movie->timeline.frames[1].value(1).instanceName == QStringLiteral("a") &&
                  s.movie->timeline.frames[1].value(1).matrix.dx() == 5,
              "PlaceObject2 Replace re-applies the tag to the standing child and keeps its name");
        s.open(dir + "/avm1-placeobject2-replace-inherits-matrix-swf3-demo.swf");
        check(s.playable && s.movie->timeline.frames[1].contains(3) &&
                  !s.movie->timeline.frames[1].contains(9) &&
                  s.movie->timeline.frames[1].value(3).id == 2 &&
                  s.movie->timeline.frames[1].value(3).instanceName == QStringLiteral("overlay") &&
                  s.movie->timeline.frames[1].value(3).matrix.dx() == 250 &&
                  s.movie->timeline.frames[1].value(3).matrix.dy() == 100,
              "PlaceObject2 Replace without HasMatrix inherits the standing child's transform and a Replace at an empty depth emits nothing");
        s.open(dir + "/avm1-define-text-glyph-ink-demo.swf");
        // The fixture's DefineText of two rectangle glyphs lands a fractional right
        // edge at 19.53125 px and bottom edge at 30.859375 px. This pinned software
        // baseline preserves the observed pure runs (white x0..19 and x50..69 on
        // black); the custom local SwBackend is not production-renderer ground truth.
        check(s.playable && s.movie->render(0, {650, 550}).pixelColor(19, 15) == QColor(255, 255, 255) &&
                  s.movie->render(0, {650, 550}).pixelColor(20, 15) == QColor(0, 0, 0) &&
                  s.movie->render(0, {650, 550}).pixelColor(10, 30) == QColor(255, 255, 255) &&
                  s.movie->render(0, {650, 550}).pixelColor(10, 31) == QColor(0, 0, 0) &&
                  s.movie->render(0, {650, 550}).pixelColor(50, 15) == QColor(255, 255, 255) &&
                  s.movie->render(0, {650, 550}).pixelColor(69, 15) == QColor(255, 255, 255) &&
                  s.movie->render(0, {650, 550}).pixelColor(70, 15) == QColor(0, 0, 0),
              "DefineText glyph fills must use binary pixel-center coverage to the authored advances");
        s.open(dir + "/invalid-remove-demo.swf");
        check(s.playable && !s.movie->render(0, {650, 550}).isNull(),
              "Empty remove-depth demo was not handled safely");
        s.open(dir + "/frame-count-mismatch-demo.swf");
        // The reference never compares the header's declared frame count against the tag
        // stream: `determine_next_frame` (../RuffleTrace/core/src/display_object/movie_clip.rs:1356-1374)
        // steps the playhead from `frames_loaded()`, the decoded count, so a producer that
        // over-declares still plays what it emitted. Verified on the reference worker: four
        // ticks at 1/30 land `advanced tick=1 paused=false` every time and the root's
        // `avm1.clip._root.currentFrame` stays 1, so the mismatch is a diagnostic only and
        // the single decoded frame keeps rendering.
        check(s.playable && s.movie->swf.frames == 2 && s.movie->timeline.frames.size() == 1 &&
                  s.movie->render(0, {650, 550}).pixelColor(10, 10) == QColor(24, 34, 52),
              "Frame-count mismatch demo was not playable through its decoded frame");
        s.resume();
        s.advance(frameSecondsAt30Fps);
        s.advance(frameSecondsAt30Fps);
        s.advance(frameSecondsAt30Fps);
        // Compare the playhead on the scalar surface both engines publish: the reference
        // answers `avm1.clip._root.currentFrame`=1 and `playing`=0 after four ticks, and
        // NSR's session tick keeps counting because only the root clip's playhead froze.
        const auto mismatchScalars = s.debugScalarState();
        check(mismatchScalars.value("avm1.clip._root.currentFrame").toDouble(-1.) == 1. &&
                  !nsr::avmTruthy(mismatchScalars.value("avm1.clip._root.playing").toDouble(-1.)) &&
                  s.movie->render(0, {650, 550}).pixelColor(10, 10) == QColor(24, 34, 52),
              "Frame-count mismatch demo walked past the frames it decoded");
        s.open(dir + "/background-change-demo.swf");
        check(s.playable && s.movie->swf.frames == 2,
              "Background-change demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(10, 10) == QColor(24, 34, 52) &&
                  s.movie->render(1, {650, 550}).pixelColor(10, 10) == QColor(90, 40, 120),
              "Background-change demo did not update the rendered background");
        s.open(dir + "/frame-label-demo.swf");
        check(s.playable && s.movie->frameLabels.value(0) == "intro" &&
                  s.movie->frameLabels.value(1) == "play",
              "Frame-label demo labels were not parsed");
        check(s.movie->frameForLabel("intro") == 1 && s.movie->frameForLabel("play") == 2 &&
                  s.movie->frameIndexForLabel("intro") == 0 &&
                  s.movie->frameIndexForLabel("play") == 1 &&
                  !s.movie->frameForLabel("missing"),
              "Frame-label lookup did not return one-based frame numbers");
        check(!s.movie->frameAnchors.contains(0) && s.movie->frameAnchors.contains(1),
              "Frame-label anchor flag was not preserved");
        check(s.gotoLabel("play") && s.tick == 1 && s.paused,
              "AvmSession labeled stop navigation failed");
        check(s.gotoLabel("intro", true) && s.tick == 0 && !s.paused,
              "AvmSession labeled play navigation failed");
        check(!s.gotoLabel("missing"), "Unknown frame label was accepted");
        // Ruffle applies a goto's Play request before the destination frame's
        // actions, then drains the queued DoAction at the start of the next tick,
        // so the authored Stop on frame 2 wins. NSR used to leave the root playing
        // and advance past that frame; running the Stop inline would fix the
        // playhead but move the action one step too early.
        s.open(dir + "/avm1-goto-play-stop-demo.swf");
        check(s.gotoLabel("Wait", true) && s.tick == 1 && !s.paused,
              "A labeled Play navigation did not reach the destination frame");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        check(s.tick == 1 && s.paused &&
                  s.debugScalarState().value(QStringLiteral("avm1.clip._root.playing")).toDouble() == 0.,
              "The destination frame's authored Stop was not queued for the next tick");
        s.open(dir + "/avm1-case-insensitive-label-demo.swf");
        check(s.playable && s.movie->frameLabels.value(0) == "Start" &&
                  s.movie->frameForLabel("start") == 1,
              "AVM1 frame-label lookup was not ASCII case-insensitive");
        s.open(dir + "/label-edge-demo.swf");
        check(s.playable && s.movie->frameLabels.value(1) == "ümlaut" &&
                  s.movie->frameForLabel("same") == 1 && s.movie->frameForLabel("ümlaut") == 2,
              "Duplicate or UTF-8 frame labels were not resolved deterministically");
        s.pause();
        s.save(tmp.path() + "/label-state.nsstate");
        nsr::AvmSession labelRestored;
        labelRestored.restore(tmp.path() + "/label-state.nsstate");
        check(labelRestored.tick == 0 && labelRestored.paused,
              "Paused labeled-navigation state was not restored");
        s.open(dir + "/bad-frame-label-demo.swf");
        check(s.movie->frameLabels.isEmpty() && s.movie->timeline.frames.size() == 1 &&
                  s.movie->warnings.join(" ").contains("FrameLabel tag decode failed"),
              "Malformed FrameLabel was not skipped within its bounded tag");
        s.open(dir + "/sprite-label-demo.swf");
        check(s.playable && s.movie->sprites.contains(50) &&
                  s.movie->sprites[50].labels.value(0) == "child-start" &&
                  s.movie->sprites[50].labels.value(1) == "child-end" &&
                  s.movie->sprites[50].anchors.contains(1),
              "Nested sprite frame labels were not preserved");
        check(s.movie->sprites[50].frameForLabel("child-start") == 1 &&
                  s.movie->sprites[50].frameForLabel("child-end") == 2 &&
                  s.movie->sprites[50].frameIndexForLabel("child-start") == 0 &&
                  !s.movie->sprites[50].frameForLabel("missing"),
              "Nested sprite frame-label lookup was incorrect");
        s.open(dir + "/sprite-background-demo.swf");
        check(s.playable && s.movie->sprites.contains(52) &&
                  s.movie->sprites[52].backgroundFrames.value(0) == QColor(18, 36, 54),
              "Nested sprite background change was not preserved");
        s.open(dir + "/bad-sprite-label-demo.swf");
        check(s.movie->sprites.contains(51) && s.movie->sprites[51].frames.size() == 1 &&
                  s.movie->warnings.join(" ").contains("FrameLabel tag decode failed"),
              "Malformed nested FrameLabel was not skipped within its bounded tag");
        s.open(dir + "/large-bad-sprite-label-demo.swf");
        check(s.movie && s.movie->timeline.frames.size() >= 1 &&
                  s.movie->warnings.join(" ").contains("FrameLabel tag decode failed"),
              "Large malformed nested sprite label did not recover at its bounded tag");
        s.open(dir + "/medium-bad-sprite-label-demo.swf");
        check(s.movie && s.movie->timeline.frames.size() >= 1 &&
                  s.movie->warnings.join(" ").contains("FrameLabel tag decode failed"),
              "Medium malformed nested sprite label did not recover at its bounded tag");
        // The reference logs the failed DoAbles/SymbolClass tag and keeps
        // loading (tag_utils.rs:86-90), so the demo degrades instead.
        bool badSymbolClassLoaded = false;
        try {
            s.open(dir + "/bad-symbolclass-demo.swf");
            badSymbolClassLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(badSymbolClassLoaded, "Malformed SymbolClass demo was rejected instead of degraded like the reference");
        auto doc = QJsonDocument::fromJson(data);
        auto object = doc.object();
        object["sha256"] = "wrong";
        QFile corrupt(tmp.path() + "/bad.nsstate");
        check(corrupt.open(QIODevice::WriteOnly), "Cannot write corrupt test");
        corrupt.write(QJsonDocument(object).toJson());
        corrupt.close();
        bool rejected = false;
        try {
            restored.restore(corrupt.fileName());
        } catch (...) {
            rejected = true;
        }
        check(rejected && restored.tick == nativeRestoredTick,
              "Invalid state was accepted or damaged current session");
        for (auto name : {"missing-character.swf", "cyclic-sprite.swf"}) {
            s.open(dir + "/" + name);
            check(!s.playable, "Invalid character graph accepted");
            check(!s.movie->render(0, {650, 550}).isNull(), "Diagnostic render failed");
        }
        // The reference's tag decoder keeps a duplicate DefineCharacter as a
        // dictionary overwrite (tag_utils.rs:86-90 keeps decoding after any
        // per-tag parse failure), so the movie loads instead of failing.
        bool duplicateLoaded = false;
        try {
            s.open(dir + "/duplicate-character.swf");
            duplicateLoaded = s.movie != nullptr;
        } catch (...) {
        }
        check(duplicateLoaded, "Duplicate character was rejected instead of overwritten like the reference");
        s.open(dir + "/unsupported.swf");
        check(!s.playable && s.paused && s.capabilityState() == "unsupported",
              "Unsupported tag capability was not reported");
        s.open(dir + "/opaque-tag-demo.swf");
        check(s.playable && s.movie->opaqueTags.value(253).size() == 1 &&
                  !s.movie->warnings.contains("Tag 25 is not implemented") &&
                  !s.movie->warnings.contains("Tag 93 is not implemented") &&
                  !s.movie->assets.empty() && s.movie->assets.back().kind == "OpaqueTag",
              "Bounded producer metadata tag was not retained safely");
        s.open(dir + "/opaque-high-tag-demo.swf");
        check(s.playable && s.movie->opaqueTags.value(1002).size() == 1,
              "Bounded high producer metadata tag was not retained safely");
        s.open(dir + "/unsupported.swf");
        s.save(state);
        auto timelineState = QJsonDocument::fromJson(bytes(state)).object();
        check(timelineState["runtimeState"] == "timeline" &&
                  timelineState["pauseReason"] == "unsupported",
              "Paused unsupported movie did not save a timeline state");
        nsr::AvmSession timelineRestored;
        timelineRestored.restore(state);
        check(!timelineRestored.playable && timelineRestored.paused,
              "Timeline state did not restore for an unsupported movie");
        {
            const QDir fixtureDir(dir);
            const auto fixtureFiles = fixtureDir.entryList({"*.swf"}, QDir::Files, QDir::Name);
            check(fixtureFiles.contains("avm1-demo.swf") && fixtureFiles.contains("avm2-demo.swf") &&
                      fixtureFiles.contains("text-placeholder-demo.swf") &&
                      fixtureFiles.contains("interactive-placeholder-demo.swf") &&
                      fixtureFiles.contains("bad-abc-demo.swf") && fixtureFiles.size() >= 60,
                  "Generated compatibility corpus is incomplete");
            for (const auto &fixture : fixtureFiles) {
                const auto path = fixtureDir.filePath(fixture);
                bool rejectedFixture = false;
                QString fixtureError;
                try {
                    s.open(path);
                    if (s.movie)
                        check(!s.movie->render(0, {320, 240}).isNull(), "Fixture smoke render failed");
                } catch (const std::exception &error) {
                    rejectedFixture = true;
                    fixtureError = QString::fromLocal8Bit(error.what());
                }
                // The reference's decode_tags logs a tag whose content fails to
                // parse and continues with the next tag (../RuffleTrace/core/src/
                // tag_utils.rs:86-90), so malformed TAG CONTENT degrades to a
                // warning on both engines; only container-level defects (a
                // declared size past the input limit, an undecodable LZMA body)
                // still reject the whole movie, matching ruffle's rejections,
                // plus the branch-domain refusal: a jump before the action
                // block start crashes the reference (activation.rs:545), so
                // NSR refuses that movie too, gracefully.
                const auto expectedRejected = fixture == "oversize.swf" ||
                                              fixture == "truncated-zws.swf" ||
                                              fixture == "avm1-branch-recovery-demo.swf";
                check(rejectedFixture == expectedRejected,
                      ("Unexpected fixture result: " + fixture +
                       (fixtureError.isEmpty() ? QString() : " (" + fixtureError + ")"))
                          .toStdString().c_str());
            }
        }
        // A parent loop that re-places a child AFTER an authored RemoveObject must run the
        // fresh instance's frame-1 DoAction again. MRS's Tableau removes VarFumee1 at frame
        // 1045; the loop's frame-1 re-placement reused an object whose frame-1 entry marker
        // was still "0", so the bare Stop was skipped, frame 2's `GoToLabel Fumee1` ran, and
        // the life-loss ladder diverged. Ruffle re-instantiates and stops it at frame 1.
        nsr::AvmSession loopSession;
        loopSession.open(dir + "/avm1-parent-loop-remove-child-frame1-entry-demo.swf");
        for (int tick = 0; tick < 4; ++tick)
            loopSession.advance(0.034);
        const auto loopRootValue = loopSession.avm1GlobalProperty(QStringLiteral("_root"));
        const auto loopRoot = std::get_if<nsr::AvmObjectPtr>(&loopRootValue);
        const auto loopPValue = loopRoot && *loopRoot
                                    ? (*loopRoot)->get(QStringLiteral("p"))
                                    : nsr::AvmValue(std::monostate{});
        const auto loopP = std::get_if<nsr::AvmObjectPtr>(&loopPValue);
        const auto loopCValue = loopP && *loopP
                                    ? (*loopP)->get(QStringLiteral("c"))
                                    : nsr::AvmValue(std::monostate{});
        const auto loopC = std::get_if<nsr::AvmObjectPtr>(&loopCValue);
        const auto loopCFrame = loopC && *loopC
                                    ? (*loopC)->get(QStringLiteral("currentFrame"))
                                    : nsr::AvmValue(std::monostate{});
        const auto loopCPlaying = loopC && *loopC
                                      ? (*loopC)->get(QStringLiteral("playing"))
                                      : nsr::AvmValue(std::monostate{});
        check(loopSession.playable && loopC && *loopC &&
                  nsr::avmNumber(loopCFrame) == 1. && !nsr::avmTruthy(loopCPlaying),
              "A removed child re-placed by its parent's loop skipped its fresh frame-1 Stop");
        const auto loopDebugState = loopSession.debugScalarState();
        bool staleChildIndex = false;
        for (auto it = loopDebugState.constBegin(); it != loopDebugState.constEnd(); ++it) {
            const auto marker = it.key().lastIndexOf(QStringLiteral(".childAt"));
            if (marker < 0)
                continue;
            bool validIndex = false;
            const auto childIndex = it.key().mid(marker + 8).toInt(&validIndex);
            const auto childCountKey = it.key().left(marker) + QStringLiteral(".childCount");
            const auto count = loopDebugState.value(childCountKey).toDouble(-1.);
            staleChildIndex |= validIndex && count >= 0. && childIndex >= count;
        }
        check(!staleChildIndex,
              "AVM1 debug state retained a childAt index beyond the live childCount");
        loopSession.advance(0.034);
        const auto loopCFrameNext = loopC && *loopC
                                        ? (*loopC)->get(QStringLiteral("currentFrame"))
                                        : nsr::AvmValue(std::monostate{});
        check(loopSession.playable && loopC && *loopC && nsr::avmNumber(loopCFrameNext) == 1.,
              "The fresh frame-1 Stop on a loop re-placement did not keep the child parked");
        const auto loopNameState = loopSession.debugScalarState();
        check(loopNameState.value(QStringLiteral(
                  "avm1.clip._root.p#1.instance2#2.characterId")).toDouble() == 98. &&
                  !loopNameState.contains(QStringLiteral(
                      "avm1.clip._root.p#1.instance1#2.characterId")),
              "A timeline child re-placed after RemoveObject2 reused its old auto-name instead of taking a fresh instanceN handle");

        nsr::AvmSession freshTransformSession;
        freshTransformSession.open(
            dir + "/avm1-fresh-placement-resets-transform-demo.swf");
        freshTransformSession.advance(2. / freshTransformSession.movie->swf.fps);
        const auto freshTransformState = freshTransformSession.debugScalarState();
        check(freshTransformSession.playable &&
                  freshTransformState.value(
                      QStringLiteral("avm1.clip._root.currentFrame")).toDouble() == 3. &&
                  freshTransformState.value(
                      QStringLiteral("avm1.clip._root.p.x")).toDouble() == 160. &&
                  freshTransformState.value(
                      QStringLiteral("avm1.clip._root.p.y")).toDouble() == 240.,
              "A fresh timeline placement inherited the removed clip's script-written transform");
        freshTransformSession.close();

        // The debug-state observer walks the whole live display list like the reference worker.
        // MRS's death clip is named at depth 309 behind 150+ earlier instances; a 128-instance
        // cap hid it even though Ruffle's bounded walk still reported it. The fixture puts 150
        // depths beginning with `1` ahead of a named clip at depth 900 so the latter sorts
        // beyond the old cap without approaching the reference's scalar budget.
        s.open(dir + "/avm1-debug-state-deep-placement-demo.swf");
        s.advance(2. / (s.movie->swf.fps * s.speed));
        const auto deepState = s.debugScalarState();
        check(deepState.value(QStringLiteral("avm1.clip._root.deep#900.characterId")).toDouble() == 2. &&
                  deepState.value(QStringLiteral("avm1.clip._root.deep.characterId")).toDouble() == 2. &&
                  deepState.value(QStringLiteral("avm1.clip._root.deep.depth")).toDouble() == 900.,
              "AVM1 debug-state dropped a named placement beyond the old 128-instance cap while the reference still reported it");
        nsr::AvmSession bindingBudgetSession;
        bindingBudgetSession.open(dir + "/avm1-timeline-binding-budget-demo.swf");
        bindingBudgetSession.advance(1. / bindingBudgetSession.movie->swf.fps);
        const auto bindingBudgetRootValue = bindingBudgetSession.avm1GlobalProperty("_root");
        const auto bindingBudgetRoot =
            std::get_if<nsr::AvmObjectPtr>(&bindingBudgetRootValue);
        const auto bindingBudgetLateValue = bindingBudgetRoot && *bindingBudgetRoot
                                                ? (*bindingBudgetRoot)->get("late")
                                                : nsr::AvmValue(std::monostate{});
        const auto bindingBudgetLate =
            std::get_if<nsr::AvmObjectPtr>(&bindingBudgetLateValue);
        check(bindingBudgetSession.playable && bindingBudgetLate && *bindingBudgetLate &&
                  (*bindingBudgetLate)->childCount() == 1 &&
                  (*bindingBudgetLate)->childAt(0) &&
                  nsr::avmNumber((*bindingBudgetLate)->childAt(0)->get("characterId")) == 1.,
              "AVM1 timeline binding truncated the nested child of a late placement after 4096 instances");
        bindingBudgetSession.close();
        s.close();
        check(!s.compiler && !s.movie, "Close did not discard native code and assets");

        // Fresh AvmSession: a bare SWF4 `clip:variable` path must read the named child's
        // variable. On the authored SnakeMania route this is the check that releases
        // the root from its intro loop into the main menu.
        nsr::AvmSession colonSession;
        colonSession.open(dir + "/avm1-colon-variable-relative-demo.swf");
        colonSession.advance(1.0 / 24.0);
        const auto colonState = colonSession.debugScalarState();
        check(colonState.value(QStringLiteral("avm1.root.observedColon")).toInt() == 1 &&
                  colonState.value(QStringLiteral("avm1.clip._root.currentFrame")).toInt() == 2,
              "SWF4 colon variable path did not read the named child and release the intro loop");

        nsr::AvmSession boundsVariableSession;
        boundsVariableSession.open(
            dir + "/avm1-connect434-sibling-variable-refresh-demo.swf");
        boundsVariableSession.advance(1.0 / 24.0);
        const auto boundsVariableState = boundsVariableSession.debugScalarState();
        check(boundsVariableState.value(QStringLiteral("avm1.root.observed")).toInt() == 4 &&
                  boundsVariableState.value(
                      QStringLiteral("avm1.clip._root.brain2.height")).toDouble() == 0.,
              "Refreshing debug bounds overwrote a sibling clip's authored height variable");

        // Fresh AvmSession: ActionCall runs another frame's DoAction in that clip's
        // context, then returns without moving either playhead. Bare label, numeric
        // frame and prefixed clip:label calls each publish one observable property.
        nsr::AvmSession callSession;
        callSession.open(dir + "/avm1-action-call-demo.swf");
        callSession.advance(frameSecondsAt30Fps);
        const auto callState = callSession.debugScalarState();
        const auto &callHelperTimeline = callSession.movie->sprites[92];
        check(callHelperTimeline.frameIndexForLabel(QStringLiteral("sub"), true) == 1 &&
                  callHelperTimeline.frameIndexForLabel(QStringLiteral("sub-alias"), true) == 1,
              "FrameLabel aliases on one sprite frame were not both retained");
        check(callState.value(QStringLiteral("avm1.clip._root.currentFrame")).toInt() == 2 &&
                  callState.value(QStringLiteral("avm1.clip._root.helper.currentFrame")).toInt() == 1 &&
                  callState.value(QStringLiteral("avm1.clip._root.helper.x")).toInt() == 11 &&
                  callState.value(QStringLiteral("avm1.clip._root.helper.y")).toInt() == 22 &&
                  std::abs(callState.value(QStringLiteral("avm1.clip._root.helper.rotation"))
                               .toDouble() - 33.) < 0.01 &&
                  !callState.value(QStringLiteral("avm1.clip._root.helper.visible")).toBool(),
              "SWF4 ActionCall did not run target-frame actions and resume without seeking");
        nsr::AvmSession callCaseSession;
        callCaseSession.open(dir + "/avm1-action-call-root-label-case-swf4-demo.swf");
        callCaseSession.advance(frameSecondsAt30Fps);
        check(callCaseSession.playable &&
                  callCaseSession.debugScalarState()
                          .value(QStringLiteral("avm1.root.rootCallCount")).toInt() == 1,
              "SWF4 ActionCall did not match a root frame label case-insensitively");
        // Fresh AvmSession: a DefineMorphShape answers the START shape's declared
        // bounds for BoundsMode::Script, so a shape-tweened child reports its
        // authored box and a one-frame clip reports itself stopped from the tick
        // it appears (the reference's determine_next_frame answers NextFrame::Same
        // when frames_loaded <= 1, which stops the clip).
        nsr::AvmSession morphSession;
        morphSession.open(dir + "/avm1-morph-shape-script-bounds-swf4-demo.swf");
        morphSession.advance(1.0 / 8.0);
        const auto morphState = morphSession.debugScalarState();
        check(std::abs(morphState.value(QStringLiteral("avm1.clip._root.body#1.width")).toDouble() - 10.) < 0.01 &&
                  std::abs(morphState.value(QStringLiteral("avm1.clip._root.body#1.height")).toDouble() - 6.15) < 0.01 &&
                  std::abs(morphState.value(QStringLiteral("avm1.clip._root.width")).toDouble() - 10.) < 0.01 &&
                  std::abs(morphState.value(QStringLiteral("avm1.clip._root.height")).toDouble() - 6.15) < 0.01 &&
                  !morphState.value(QStringLiteral("avm1.clip._root.playing")).toBool() &&
                  !morphState.value(QStringLiteral("avm1.clip._root.body#1.playing")).toBool(),
              "DefineMorphShape answered empty bounds and a one-frame clip stayed playing");
        morphSession.close();

        std::cout
            << "PASS: ABC parsing, native execution, invalid bytecode, shapes, sprites, speed, "
               "pause, resolution, state restore/recompile, hash rejection, unsupported playback\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
