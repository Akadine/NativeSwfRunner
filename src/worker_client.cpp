#include "worker_client.h"
#include "logger.h"

#include <QCoreApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <algorithm>
#include <cmath>

namespace nsr {

/**
 * Emit a worker-protocol transition to the opt-in input trace.
 * @param message Human-readable description of the protocol event.
 * @remarks GUI-side frame delivery is otherwise invisible in the worker log,
 *          which made a stalled render look identical to a stopped playhead.
 */
static void traceProtocol(const QString &message) {
    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
        Logger::global().scoped("worker.protocol").debug(message.toStdString());
}

/**
 * Ask the worker to use a specific frame payload format.
 * @param process Worker process that owns the JSON-line protocol.
 * @param format Format name advertised by the worker.
 */
static void sendNegotiation(QProcess &process, const QString &format) {
    process.write(QJsonDocument({{"command", "negotiate"}, {"frames", format}})
                      .toJson(QJsonDocument::Compact));
    process.write("\n");
}

WorkerClient::WorkerClient() {
    QObject::connect(&process, &QProcess::readyReadStandardError, [this] {
        drainStandardError();
    });
    QObject::connect(&process, &QProcess::readyReadStandardOutput, [this] {
        pending += process.readAllStandardOutput();
        while (!pending.isEmpty()) {
            if (pending.startsWith("@FRAME ")) {
                const auto newline = pending.indexOf('\n');
                if (newline < 0)
                    return;
                bool ok = false;
                const auto length = pending.mid(7, newline - 7).toLongLong(&ok);
                if (!ok || length < 0 || length > 64 * 1024 * 1024) {
                    traceProtocol(QStringLiteral("invalid frame marker; clearing pending"));
                    pending.clear();
                    return;
                }
                if (pending.size() < newline + 1 + length)
                    return;
                const auto payload = pending.mid(newline + 1, length);
                pending.remove(0, newline + 1 + length);
                const auto image = workerDecodeFrame(payload, pendingFrameFormat,
                                                     pendingFrameWidth, pendingFrameHeight);
                renderInFlight = false;
                traceProtocol(QStringLiteral("frame bytes=%1 decoded=%2 tick=%3 format=%4")
                                  .arg(length)
                                  .arg(image.isNull() ? 0 : 1)
                                  .arg(pendingTick)
                                  .arg(QLatin1String(
                                      workerFrameFormatName(pendingFrameFormat))));
                if (!image.isNull() && frameHandler)
                    frameHandler(image, pendingTick, pendingPointerButtonTarget);
                dispatchIfIdle();
                continue;
            }
            const auto newline = pending.indexOf('\n');
            if (newline < 0)
                return;
            const auto line = pending.left(newline);
            pending.remove(0, newline + 1);
            QJsonParseError error;
            const auto document = QJsonDocument::fromJson(line, &error);
            if (error.error != QJsonParseError::NoError || !document.isObject())
                continue;
            const auto object = document.object();
            const auto type = object["type"].toString();
            if (type == "ready" && object["protocol"].toInt() != 2) {
                if (statusHandler)
                    statusHandler("unsupported worker protocol");
                process.kill();
                return;
            }
            if (type == "ready") {
                if (statusHandler && object["quality"].isString())
                    statusHandler(QStringLiteral("quality:%1")
                                      .arg(object["quality"].toString()));
                negotiatingFormat = QLatin1String(workerPngFrameFormat);
                const auto formats = object["frameFormats"].toArray();
                for (const auto &format : formats) {
                    if (format.toString() == QLatin1String(workerRawFrameFormat)) {
                        negotiatingFormat = QLatin1String(workerRawFrameFormat);
                        break;
                    }
                }
                awaitingNegotiation = true;
                sendNegotiation(process, negotiatingFormat);
            }
            if (type == "negotiated") {
                WorkerFrameFormat negotiated;
                awaitingNegotiation = false;
                if (workerFrameFormatFromName(object["frames"].toString(), negotiated))
                    frameFormat = negotiated;
                traceProtocol(QStringLiteral("negotiated format=%1")
                                  .arg(QLatin1String(workerFrameFormatName(frameFormat))));
            } else if (type == "error" && awaitingNegotiation &&
                       object["message"].toString() == QLatin1String("unsupported frame format") &&
                       negotiatingFormat == QLatin1String(workerRawFrameFormat)) {
                awaitingNegotiation = false;
                negotiatingFormat = QLatin1String(workerPngFrameFormat);
                sendNegotiation(process, negotiatingFormat);
            } else if (type == "advanced") {
                bool ok = false;
                pendingTick = object["tick"].toString().toULongLong(&ok);
                if (!ok)
                    pendingTick = 0;
                pendingPointerButtonTarget =
                    uint16_t(std::clamp(object["pointerButtonTarget"].toInt(), 0, 65535));
                const auto simulationFrames =
                    object["simulationFrameSequence"].toString().toULongLong(&ok);
                if (ok) {
                    if (simulationFrames > lastSimulationFrameSequence && playbackEnabled)
                        renderAfterSimulationStep = true;
                    lastSimulationFrameSequence = simulationFrames;
                }
                tickInFlight = false;
                traceProtocol(QStringLiteral("advanced tick=%1 simulation=%2 paused=%3 "
                                             "renderPending=%4")
                                  .arg(pendingTick)
                                  .arg(ok ? simulationFrames : 0)
                                  .arg(object["paused"].toBool() ? 1 : 0)
                                  .arg(renderAfterSimulationStep ? 1 : 0));
                if (statusHandler)
                    statusHandler(QStringLiteral("advanced:%1:%2:%3")
                                      .arg(pendingTick)
                                      .arg(object["paused"].toBool() ? 1 : 0)
                                      .arg(ok ? simulationFrames : 0));
                if (statusHandler && object["quality"].isString())
                    statusHandler(QStringLiteral("quality:%1")
                                      .arg(object["quality"].toString()));
                dispatchIfIdle();
            } else if (type == "frame") {
                bool ok = false;
                pendingTick = object["tick"].toString().toULongLong(&ok);
                if (!ok)
                    pendingTick = 0;
                lastSimulationFrameSequence =
                    object["simulationFrameSequence"].toString().toULongLong(&ok);
                if (!ok)
                    lastSimulationFrameSequence = 0;
                pendingFrameFormat = frameFormat;
                WorkerFrameFormat announced;
                if (workerFrameFormatFromName(object["format"].toString(), announced))
                    pendingFrameFormat = announced;
                pendingFrameWidth = object["width"].toInt(0);
                pendingFrameHeight = object["height"].toInt(0);
                if (statusHandler && object["quality"].isString())
                    statusHandler(QStringLiteral("quality:%1")
                                      .arg(object["quality"].toString()));
                traceProtocol(QStringLiteral("frame-reply tick=%1 simulation=%2 format=%3")
                                  .arg(pendingTick)
                                  .arg(ok ? lastSimulationFrameSequence : 0)
                                  .arg(QLatin1String(
                                      workerFrameFormatName(pendingFrameFormat))));
            } else if (type == "fullscreen" && statusHandler) {
                statusHandler(object["enabled"].toBool()
                                  ? QStringLiteral("fullscreen:1")
                                  : QStringLiteral("fullscreen:0"));
            } else if (type == "sound" && soundHandler) {
                soundHandler(object);
            } else if (type == "quality" && statusHandler &&
                       object["quality"].isString()) {
                statusHandler(QStringLiteral("quality:%1")
                                  .arg(object["quality"].toString()));
            } else if (type == "input-accepted") {
                if (statusHandler && object["quality"].isString())
                    statusHandler(QStringLiteral("quality:%1")
                                      .arg(object["quality"].toString()));
                if (statusHandler)
                    statusHandler(type);
                if (inputAcceptedHandler)
                    inputAcceptedHandler(object);
            } else if (type == "state-saved" && statusHandler) {
                statusHandler(QStringLiteral("state-saved:%1")
                                  .arg(object["path"].toString()));
            } else if (type == "error" && statusHandler) {
                statusHandler(QStringLiteral("worker-error:%1")
                                  .arg(object["message"].toString()));
            } else if (type == "stream-stop" && statusHandler) {
                statusHandler(QStringLiteral("stream-stop:%1").arg(object["asset"].toInt()));
            } else if (statusHandler && type != "ready")
                statusHandler(type);
        }
    });
    QObject::connect(&process, &QProcess::errorOccurred, [this](QProcess::ProcessError) {
        if (statusHandler)
            statusHandler(process.errorString());
    });
    QObject::connect(&process, &QProcess::finished, [this](int, QProcess::ExitStatus status) {
        if (status != QProcess::NormalExit)
            exitedUnexpectedly = true;
        if (statusHandler)
            statusHandler(status == QProcess::NormalExit ? "worker-exited" : "worker-crashed");
    });
}

WorkerClient::~WorkerClient() {
    stop();
}

void WorkerClient::drainStandardError() {
    const auto bytes = process.readAllStandardError();
    if (!captureStandardError)
        return;
    pendingStandardError += bytes;
    while (true) {
        const auto newline = pendingStandardError.indexOf('\n');
        if (newline < 0)
            break;
        const auto line = pendingStandardError.left(newline).trimmed();
        pendingStandardError.remove(0, newline + 1);
        if (!line.isEmpty()) {
            if (NSR_TRACE_ENABLED("NSR_TRACE_WORKER_TIMING") &&
                line.startsWith("[INFO] [worker.timing]"))
                Logger::global().scoped("worker.timing").info(line.toStdString());
            else
                Logger::global().scoped("worker.stderr").debug(line.toStdString());
        }
    }
    if (pendingStandardError.size() > 64 * 1024) {
        Logger::global().scoped("worker.stderr").debug(
            pendingStandardError.left(4096).toStdString());
        pendingStandardError.clear();
    }
}

void WorkerClient::start(const QString &workerExecutable, const QString &swfPath,
                         FrameHandler frame, StatusHandler status, SoundHandler sound,
                         bool compileNative, double scaleFactor,
                         std::optional<QString> stateFile,
                         std::optional<QString> stateDirectory,
                         std::optional<QString> inputRecordPath,
                         InputAcceptedHandler inputAccepted) {
    stop();
    frameHandler = std::move(frame);
    statusHandler = std::move(status);
    soundHandler = std::move(sound);
    inputAcceptedHandler = std::move(inputAccepted);
    this->workerExecutable = workerExecutable;
    this->swfPath = swfPath;
    this->compileNative = compileNative;
    this->scaleFactor = scaleFactor;
    stateFileOverride = std::move(stateFile);
    stateDirectoryOverride = std::move(stateDirectory);
    inputRecordPathOverride = std::move(inputRecordPath);
    exitedUnexpectedly = false;
    pending.clear();
    pendingStandardError.clear();
    captureStandardError = NSR_TRACE_ENABLED("NSR_TRACE_INPUT") ||
                           NSR_TRACE_ENABLED("NSR_TRACE_WORKER_TIMING");
    pendingTick = 0;
    lastSimulationFrameSequence = 0;
    frameFormat = WorkerFrameFormat::Png;
    pendingFrameFormat = WorkerFrameFormat::Png;
    pendingFrameWidth = 0;
    pendingFrameHeight = 0;
    negotiatingFormat = QLatin1String(workerPngFrameFormat);
    awaitingNegotiation = false;
    tickInFlight = false;
    renderInFlight = false;
    playbackEnabled = true;
    renderRequested = false;
    pendingTickSeconds = 0.;
    pendingTickSpeed = 1.;
    pendingTickFrameRate = 12.;
    renderAfterSimulationStep = false;
    QStringList arguments{"--worker", swfPath};
    if (stateFileOverride && !stateFileOverride->isEmpty())
        arguments << "--stateFile" << *stateFileOverride;
    if (stateDirectoryOverride && !stateDirectoryOverride->isEmpty())
        arguments << "--stateDir" << *stateDirectoryOverride;
    if (!compileNative)
        arguments.push_back("-nocompile");
    auto processEnvironment = QProcessEnvironment::systemEnvironment();
    // Headless probe workers retain their reference-comparison default. The
    // live GUI pins the worker to native stage pixels and applies presentation
    // scaling only after the completed stage image reaches the display surface.
    if (scaleFactor > 0. && std::isfinite(scaleFactor) &&
        !processEnvironment.contains(QStringLiteral("NSR_SWBACKEND_SCALE_FACTOR")))
        processEnvironment.insert(QStringLiteral("NSR_SWBACKEND_SCALE_FACTOR"),
                                  QString::number(scaleFactor, 'g', 12));
    if (inputRecordPathOverride) {
        if (inputRecordPathOverride->isEmpty())
            processEnvironment.remove(QStringLiteral("NSR_RECORD_INPUT"));
        else
            processEnvironment.insert(QStringLiteral("NSR_RECORD_INPUT"),
                                      *inputRecordPathOverride);
    }
    process.setProcessEnvironment(processEnvironment);
    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT") ||
        NSR_TRACE_ENABLED("NSR_TRACE_WORKER_TIMING"))
        Logger::global().scoped("worker.protocol").info(
            QStringLiteral("start scale=%1")
                .arg(processEnvironment.value(QStringLiteral("NSR_SWBACKEND_SCALE_FACTOR"),
                                              QStringLiteral("2.25")))
                .toStdString());
    process.start(workerExecutable, arguments);
}

void WorkerClient::restart() {
    if (workerExecutable.isEmpty() || swfPath.isEmpty())
        return;
    auto frame = frameHandler;
    auto status = statusHandler;
    auto sound = soundHandler;
    auto inputAccepted = inputAcceptedHandler;
    start(workerExecutable, swfPath, std::move(frame), std::move(status), std::move(sound),
          compileNative, scaleFactor, stateFileOverride, stateDirectoryOverride,
          inputRecordPathOverride,
          std::move(inputAccepted));
}

void WorkerClient::send(const QJsonObject &command) {
    if (!running())
        return;
    process.write(QJsonDocument(command).toJson(QJsonDocument::Compact));
    process.write("\n");
}

void WorkerClient::setInputRecordingPath(const QString &path) {
    inputRecordPathOverride = path;
    send({{"command", "input-record"}, {"path", path}});
}

void WorkerClient::setPlaybackEnabled(bool enabled) {
    playbackEnabled = enabled;
    if (enabled)
        return;
    pendingTickSeconds = 0.;
    renderRequested = false;
    renderAfterSimulationStep = false;
}

void WorkerClient::advance(double seconds, double speed, double frameRate) {
    if (!running() || !playbackEnabled || !std::isfinite(seconds) || seconds <= 0.)
        return;
    // The renderer and simulation share one worker. If a frame takes longer than
    // wall-clock frame time, discard old elapsed time rather than queueing seconds
    // of playback behind the image currently shown. This keeps pointer input close
    // to the presented scene; playback runs at the worker's sustainable rate.
    pendingTickSeconds = workerCappedPendingTickSeconds(
        pendingTickSeconds, seconds, frameRate, speed);
    pendingTickSpeed = speed;
    pendingTickFrameRate = std::max(1., frameRate);
}

void WorkerClient::requestRender() {
    if (playbackEnabled)
        renderRequested = true;
}

bool WorkerClient::stepFrame() {
    if (!running() || playbackEnabled)
        return false;
    traceProtocol(QStringLiteral("send single-frame step"));
    // Keep the worker protocol identical to the probe route: `frame=1` followed
    // by a separate render request. This is deliberately available only while
    // normal wall-clock playback is gated off.
    send({{"command", "frame"}});
    send({{"command", "render"}});
    return true;
}

bool WorkerClient::dispatchIfIdle() {
    if (!running() || !playbackEnabled)
        return false;
    const auto decision =
        workerNextDispatch(renderAfterSimulationStep, renderRequested, pendingTickSeconds,
                           pendingTickFrameRate, pendingTickSpeed, tickInFlight, renderInFlight);
    if (decision == WorkerDispatch::Tick) {
        // Keep each worker command to at most one movie frame. `advance` also
        // bounds pending wall time, so a slow game can't monopolize the worker
        // catching up to a scene that is already stale on screen.
        const auto step = workerCatchUpFrameStepSeconds(
            pendingTickSeconds, pendingTickFrameRate, pendingTickSpeed);
        pendingTickSeconds -= step;
        renderAfterSimulationStep = false;
        renderRequested = false;
        tickInFlight = true;
        traceProtocol(QStringLiteral("send tick seconds=%1 pending=%2 speed=%3 frameRate=%4")
                          .arg(step, 0, 'f', 6)
                          .arg(pendingTickSeconds, 0, 'f', 6)
                          .arg(pendingTickSpeed, 0, 'f', 3)
                          .arg(pendingTickFrameRate, 0, 'f', 3));
        send({{"command", "tick"}, {"seconds", step}, {"speed", pendingTickSpeed}});
        return false;
    }
    if (decision == WorkerDispatch::Render) {
        const auto afterSimulation = renderAfterSimulationStep;
        const auto requested = renderRequested;
        renderRequested = false;
        renderAfterSimulationStep = false;
        renderInFlight = true;
        traceProtocol(QStringLiteral("send render afterSimulation=%1 requested=%2")
                          .arg(afterSimulation ? 1 : 0)
                          .arg(requested ? 1 : 0));
        send({{"command", "render"}});
        return true;
    }
    return false;
}

void WorkerClient::stop() {
    if (running()) {
        process.blockSignals(true);
        send({{"command", "quit"}});
        if (!process.waitForFinished(1000))
            process.kill();
        process.waitForFinished(1000);
        process.blockSignals(false);
    }
    frameHandler = {};
    statusHandler = {};
    soundHandler = {};
    inputAcceptedHandler = {};
    pending.clear();
    exitedUnexpectedly = false;
    tickInFlight = false;
    renderInFlight = false;
    playbackEnabled = true;
    renderRequested = false;
    renderAfterSimulationStep = false;
    pendingTickSeconds = 0.;
    pendingTickSpeed = 1.;
    pendingTickFrameRate = 12.;
    lastSimulationFrameSequence = 0;
    frameFormat = WorkerFrameFormat::Png;
    pendingFrameFormat = WorkerFrameFormat::Png;
    pendingFrameWidth = 0;
    pendingFrameHeight = 0;
    negotiatingFormat = QLatin1String(workerPngFrameFormat);
    awaitingNegotiation = false;
}

bool WorkerClient::running() const {
    return process.state() != QProcess::NotRunning;
}

} // namespace nsr
