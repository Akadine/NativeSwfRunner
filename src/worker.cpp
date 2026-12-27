#include "worker.h"

#include "artifact.h"
#include "logger.h"
#include "runnable.h"
#include "avm_session.h"
#include "worker_frame.h"
#include "worker_viewport.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDataStream>
#include <QFile>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTextStream>
#include <QElapsedTimer>
#include <QDir>
#include <QStandardPaths>
#include <algorithm>

namespace nsr {

static void reply(QTextStream &out, const QJsonObject &object) {
    out << QJsonDocument(object).toJson(QJsonDocument::Compact) << '\n';
    out.flush();
}

// The reference worker reports its playhead as a 1-based frame number
// (`Player.current_frame()`); this session's clock is a 0-based frame index, so
// every worker reply adds one so a shared probe route compares the same frame.
static QString workerTick(const AvmSession &session) {
    return QString::number(session.tick + 1);
}

static void sendFrame(const QByteArray &png) {
    QFile output;
    if (!output.open(stdout, QIODevice::WriteOnly, QFileDevice::DontCloseHandle))
        return;
    output.write(QByteArray("@FRAME ") + QByteArray::number(png.size()) + '\n');
    output.write(png);
    output.flush();
}

static void sendSoundEvents(QTextStream &out, AvmSession &session) {
    for (const auto &event : session.takeSoundEvents()) {
        if (event.action == QStringLiteral("stopStream")) {
            reply(out, {{"type", "stream-stop"}, {"asset", int(event.assetId)}});
            continue;
        }
        QJsonArray positions, leftLevels, rightLevels;
        for (const auto value : event.envelopePositions44)
            positions.append(double(value));
        for (const auto value : event.envelopeLeftLevels)
            leftLevels.append(int(value));
        for (const auto value : event.envelopeRightLevels)
            rightLevels.append(int(value));
        reply(out, {{"type", "sound"},
                    {"action", event.action},
                    {"asset", int(event.assetId)},
                    {"stream", event.stream},
                    {"streamStartFrame", event.streamStartFrame
                                              ? QJsonValue(double(*event.streamStartFrame))
                                              : QJsonValue(QJsonValue::Undefined)},
                    {"position", event.position},
                    {"volume", event.volume},
                    {"pan", event.pan},
                    {"syncNoMultiple", event.syncNoMultiple},
                    {"hasInPoint", event.hasInPoint},
                    {"inPoint", double(event.inPoint)},
                    {"hasOutPoint", event.hasOutPoint},
                    {"outPoint", double(event.outPoint)},
                    {"hasLoops", event.hasLoops},
                    {"loopCount", int(event.loopCount)},
                    {"envelopePositions44", positions},
                    {"envelopeLeftLevels", leftLevels},
                    {"envelopeRightLevels", rightLevels}});
    }
}

int runWorker(int argc, char **argv, bool compileNative) {
    if (argc < 3)
        return 2;
    try {
        auto logger = Logger::global();
        const auto configuredLogLevel = qEnvironmentVariable("NSR_LOG_LEVEL").trimmed();
        logger.setMinimum(configuredLogLevel.compare(QStringLiteral("info"),
                                                       Qt::CaseInsensitive) == 0
                              ? LogLevel::Info
                              : LogLevel::Debug);
        const bool jsonTrace = qEnvironmentVariableIntValue("NSR_AVM1_TRACE_JSON") == 1;
        logger.setSink([jsonTrace](const LogRecord &record) {
            QTextStream error(stderr);
            if (jsonTrace && record.scope == "avm1.trace") {
                // A single trace() may contain newlines, empty text, or a log prefix.
                const QJsonObject entry{{"trace", QString::fromStdString(record.message)}};
                reply(error, entry);
                return;
            }
            error << '[' << logLevelName(record.level) << ']';
            if (!record.scope.empty())
                error << " [" << QString::fromStdString(record.scope) << ']';
            error << ' ' << QString::fromStdString(record.message) << '\n';
            error.flush();
        });
        auto sourcePath = QString::fromLocal8Bit(argv[2]);
        QString stateFilePath;
        auto stateDirectory =
            QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                .filePath(QStringLiteral("states"));
        QString routeFilePath;
        auto routeDirectory = QDir::current().filePath(QStringLiteral("debug-tmp/route-checkpoints/nsr"));
        for (int index = 3; index < argc; ++index) {
            const auto option = QString::fromLocal8Bit(argv[index]);
            if ((option == QStringLiteral("--stateFile") ||
                 option == QStringLiteral("--stateDir") ||
                 option == QStringLiteral("--routeFile") ||
                 option == QStringLiteral("--routeDir")) && index + 1 >= argc)
                fail(option + QStringLiteral(" requires a path"));
            if (option == QStringLiteral("--stateFile"))
                stateFilePath = QString::fromLocal8Bit(argv[++index]);
            else if (option == QStringLiteral("--stateDir"))
                stateDirectory = QString::fromLocal8Bit(argv[++index]);
            else if (option == QStringLiteral("--routeFile"))
                routeFilePath = QString::fromLocal8Bit(argv[++index]);
            else if (option == QStringLiteral("--routeDir"))
                routeDirectory = QString::fromLocal8Bit(argv[++index]);
            else
                fail(QStringLiteral("Unknown worker option: %1").arg(option));
        }
        if (!stateFilePath.isEmpty() && !routeFilePath.isEmpty())
            fail("A worker cannot load both a runtime state and a probe route");
        if (QFileInfo(sourcePath).suffix().compare("nsr-run", Qt::CaseInsensitive) == 0) {
            const auto manifest = RunnableManifest::read(sourcePath);
            sourcePath = manifest.resolveSwf(sourcePath);
            if (sourcePath.isEmpty())
                fail("The runnable's original SWF is missing; place it beside the manifest.");
            QFile source(sourcePath);
            if (!source.open(QIODevice::ReadOnly))
                fail(source.errorString());
            const auto hash = QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
            if (hash != manifest.swfSha256)
                fail("The runnable's original SWF has changed.");
        }
        const auto scaleFactor = workerScaleFactorFromValue(
            qEnvironmentVariable("NSR_SWBACKEND_SCALE_FACTOR"));
        AvmSession session;
        QJsonObject probeRoute;
        if (!routeFilePath.isEmpty()) {
            QFile routeFile(routeFilePath);
            if (!routeFile.open(QIODevice::ReadOnly))
                fail(QStringLiteral("Cannot open probe route: %1").arg(routeFile.errorString()));
            if (routeFile.size() > 20 * 1024 * 1024)
                fail("Probe route is too large");
            QJsonParseError routeError;
            const auto routeDocument = QJsonDocument::fromJson(routeFile.readAll(), &routeError);
            if (routeError.error != QJsonParseError::NoError || !routeDocument.isObject())
                fail("Invalid probe route JSON");
            const auto routeObject = routeDocument.object();
            if (routeObject["format"] != "NativeSwfRunner.probe-route" ||
                routeObject["version"].toInt() != 1 ||
                routeObject["swf"].toString() != sourcePath ||
                !routeObject["commands"].isArray() ||
                routeObject["commands"].toArray().size() > 1000000)
                fail("Invalid probe route or mismatched SWF");
            QFile source(sourcePath);
            if (!source.open(QIODevice::ReadOnly))
                fail(QStringLiteral("Cannot open the requested SWF: %1")
                         .arg(source.errorString()));
            const auto requestedHash =
                QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256).toHex();
            if (routeObject["swfSha256"].toString().toLatin1() != requestedHash)
                fail("The probe route belongs to a different SWF");
            probeRoute = routeObject;
            session.open(sourcePath, compileNative);
        } else if (!stateFilePath.isEmpty()) {
            QFile stateFile(stateFilePath);
            if (!stateFile.open(QIODevice::ReadOnly))
                fail(QStringLiteral("Cannot open state file: %1").arg(stateFile.errorString()));
            if (stateFile.size() > 20 * 1024 * 1024)
                fail("State file is too large");
            QJsonParseError stateError;
            const auto stateDocument = QJsonDocument::fromJson(stateFile.readAll(), &stateError);
            if (stateError.error != QJsonParseError::NoError || !stateDocument.isObject())
                fail("Invalid state file JSON");
            session.restore(stateFilePath);
            QFile source(sourcePath);
            if (!source.open(QIODevice::ReadOnly))
                fail(QStringLiteral("Cannot open the requested SWF: %1")
                         .arg(source.errorString()));
            const auto requestedHash =
                QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
            if (!session.movie || requestedHash.toHex() != session.movie->hash)
                fail("The state file belongs to a different SWF");
            // State files are captured while paused; after restoration the live
            // worker resumes at the saved next-frame boundary without a warm-up tick.
            session.resume();
        } else {
            session.open(sourcePath, compileNative);
        }
        stateDirectory = QDir::cleanPath(QFileInfo(stateDirectory).absoluteFilePath());
        routeDirectory = QDir::cleanPath(QFileInfo(routeDirectory).absoluteFilePath());
        // The logical viewport follows the movie stage so probe points stay in movie-pixel
        // space. The physical worker surface and incoming pointer coordinates are both
        // multiplied by the desktop scale factor below.
        auto logicalResolution = session.resolution;
        if (session.movie && session.movie->swf.width > 0 && session.movie->swf.height > 0)
            logicalResolution = QSize(session.movie->swf.width, session.movie->swf.height);
        session.resolution = workerViewportForScale(logicalResolution, scaleFactor);
        if (session.resolution.isEmpty())
            fail("Invalid physical worker resolution");
        if (!stateFilePath.isEmpty()) {
            // Restore is performed while paused. Rebuild the derived renderer
            // surface before the first resumed frame is requested.
            session.renderFrame(session.resolution);
        }
        if (!probeRoute.isEmpty()) {
            const auto commands = probeRoute["commands"].toArray();
            for (const auto &entry : commands) {
                const auto command = entry.toObject();
                const auto name = command["command"].toString();
                if (name == "frame") {
                    session.advanceFrames(1);
                } else if (name == "tick") {
                    if (command.contains("speed"))
                        session.speed = std::clamp(command["speed"].toDouble(session.speed),
                                                   .05, 100.);
                    session.advance(command["seconds"].toDouble());
                } else if (name == "input") {
                    const QPointF inputPoint(command["x"].toDouble(),
                                             command["y"].toDouble());
                    const auto point = command["physicalPixels"].toBool()
                                           ? inputPoint
                                           : workerInputPointForScale(inputPoint, scaleFactor);
                    session.enqueueInput(
                        {command["event"].toString(), point.x(), point.y(),
                         command["pressed"].toBool(), command["modifiers"].toInt(),
                         command.contains("textinput")
                             ? command["textinput"].toBool()
                             : true});
                    session.advance(0.);
                } else if (name == "goto") {
                    if (!session.gotoLabel(command["label"].toString(),
                                           command["play"].toBool()))
                        fail("Probe checkpoint contains an unknown frame label");
                } else if (name == "pause") {
                    session.pause(PauseReason::Game);
                } else if (name == "resume") {
                    session.resume();
                } else if (name == "focus") {
                    session.setFocus(command["focused"].toBool());
                } else {
                    fail(QStringLiteral("Probe checkpoint contains an unsupported command: %1")
                             .arg(name));
                }
            }
            bool frameOk = false;
            const auto playheadByEngine = probeRoute["playheadFrame"].toObject();
            const auto savedPlayhead = playheadByEngine.isEmpty()
                                           ? probeRoute["playheadFrame"].toString()
                                           : playheadByEngine["nsr"].toString();
            const auto expectedFrame =
                savedPlayhead.toULongLong(&frameOk);
            bool sequenceOk = false;
            const auto sequenceByEngine =
                probeRoute["simulationFrameSequence"].toObject();
            const auto savedSequence = sequenceByEngine.isEmpty()
                                           ? probeRoute["simulationFrameSequence"].toString()
                                           : sequenceByEngine["nsr"].toString();
            const auto expectedSequence =
                savedSequence.toULongLong(&sequenceOk);
            bool currentFrameOk = false;
            const auto currentFrame = workerTick(session).toULongLong(&currentFrameOk);
            if (!frameOk || !sequenceOk || !currentFrameOk || currentFrame != expectedFrame ||
                session.simulationFrameSequence != expectedSequence)
                fail("Probe checkpoint replay did not reach its recorded frame");
        }
        const auto artifact = GameArtifactManager().inspect(sourcePath);
        QTextStream in(stdin), out(stdout);
        const auto sendFullScreenRequest = [&] {
            if (const auto request = session.takeFullScreenRequest())
                reply(out, {{"type", "fullscreen"}, {"enabled", *request}});
        };
        const bool traceTiming = NSR_TRACE_ENABLED("NSR_TRACE_WORKER_TIMING");
        QElapsedTimer timingWindow;
        timingWindow.start();
        quint64 timingFrames = 0;
        quint64 timingTicks = 0;
        quint64 timingRenders = 0;
        qint64 timingTickUs = 0;
        qint64 timingMaxTickUs = 0;
        qint64 timingRenderUs = 0;
        qint64 timingMaxRenderUs = 0;
        const auto reportTiming = [&] {
            if (!traceTiming || timingWindow.elapsed() < 1000)
                return;
            const auto elapsedMs = timingWindow.restart();
            const auto simFps = elapsedMs > 0 ? timingFrames * 1000. / elapsedMs : 0.;
            const auto renderFps = elapsedMs > 0 ? timingRenders * 1000. / elapsedMs : 0.;
            logger.scoped("worker.timing").info(
                QString("window_ms=%1 frames=%2 sim_fps=%3 ticks=%4 tick_avg_ms=%5 "
                        "tick_max_ms=%6 renders=%7 render_fps=%8 render_avg_ms=%9 "
                        "render_max_ms=%10 frames_per_render=%11")
                    .arg(elapsedMs).arg(timingFrames).arg(simFps, 0, 'f', 1)
                    .arg(timingTicks)
                    .arg(timingTicks ? timingTickUs / (1000. * timingTicks) : 0., 0, 'f', 3)
                    .arg(timingMaxTickUs / 1000., 0, 'f', 3)
                    .arg(timingRenders).arg(renderFps, 0, 'f', 1)
                    .arg(timingRenders ? timingRenderUs / (1000. * timingRenders) : 0., 0, 'f', 3)
                    .arg(timingMaxRenderUs / 1000., 0, 'f', 3)
                    .arg(timingRenders ? double(timingFrames) / timingRenders : 0., 0, 'f', 2)
                    .toStdString());
            timingFrames = timingTicks = timingRenders = 0;
            timingTickUs = timingMaxTickUs = timingRenderUs = timingMaxRenderUs = 0;
        };
        sendFullScreenRequest();
        reply(out, {{"type", "ready"},
                    {"protocol", 2},
                    {"frames", QLatin1String(workerPngFrameFormat)},
                    {"frameFormats",
                     QJsonArray{QLatin1String(workerPngFrameFormat),
                                QLatin1String(workerRawFrameFormat)}},
                    {"playable", session.playable},
                    {"capability", session.capabilityState()},
                    {"quality", session.movie->stageQuality->token()},
                    {"compilationPlan", artifact.codeCurrent},
                    {"assetSource", sourcePath},
                    {"tick", workerTick(session)},
                    {"simulationFrameSequence", QString::number(session.simulationFrameSequence)},
                    {"stateFile", stateFilePath},
                    {"routeFile", routeFilePath},
                    {"width", session.resolution.width()},
                    {"height", session.resolution.height()}});
        int selectedStateSlot = 1;
        int selectedRouteSlot = std::clamp(probeRoute["slot"].toInt(1), 1, 6);
        WorkerFrameFormat frameFormat = WorkerFrameFormat::Png;
        const auto renderFrame = [&session, &out, &frameFormat] {
            const auto image = session.renderFrame(session.resolution);
            QByteArray encoded;
            auto width = image.width();
            auto height = image.height();
            if (frameFormat == WorkerFrameFormat::RawRgba8888) {
                const auto raw = workerEncodeRawFrame(image);
                encoded = raw.bytes;
                width = raw.width;
                height = raw.height;
            } else {
                QBuffer buffer(&encoded);
                buffer.open(QIODevice::WriteOnly);
                image.save(&buffer, "PNG");
            }
            reply(out, {{"type", "frame"},
                        {"format", QLatin1String(workerFrameFormatName(frameFormat))},
                        {"width", width},
                        {"height", height},
                        {"tick", workerTick(session)},
                        {"pointerButtonTarget", int(session.pointerButtonTarget)},
                        {"quality", session.movie->stageQuality->token()},
                        {"simulationFrameSequence",
                         QString::number(session.simulationFrameSequence)}});
            sendFrame(encoded);
        };
        QString line;
        while (in.readLineInto(&line)) {
            if (line.trimmed().isEmpty())
                continue;
            QJsonParseError error;
            const auto document = QJsonDocument::fromJson(line.toUtf8(), &error);
            if (error.error != QJsonParseError::NoError || !document.isObject()) {
                reply(out, {{"type", "error"}, {"message", "invalid command JSON"}});
                continue;
            }
            const auto command = document.object();
            const auto name = command["command"].toString();
            if (name == "quit") {
                reply(out, {{"type", "bye"}});
                return 0;
            }
            if (name == "negotiate") {
                WorkerFrameFormat requested;
                if (!workerFrameFormatFromName(command["frames"].toString(), requested)) {
                    reply(out, {{"type", "error"}, {"message", "unsupported frame format"}});
                    continue;
                }
                frameFormat = requested;
                reply(out, {{"type", "negotiated"},
                            {"frames", QLatin1String(workerFrameFormatName(frameFormat))}});
                renderFrame();
                sendSoundEvents(out, session);
                continue;
            }
            if (name == "tick") {
                if (command.contains("speed"))
                    session.speed = std::clamp(command["speed"].toDouble(session.speed),
                                               .05, 100.);
                const auto previousFrame = session.simulationFrameSequence;
                QElapsedTimer operationTimer;
                operationTimer.start();
                session.advance(command["seconds"].toDouble());
                sendFullScreenRequest();
                const auto elapsedUs = operationTimer.nsecsElapsed() / 1000;
                ++timingTicks;
                timingFrames += session.simulationFrameSequence - previousFrame;
                timingTickUs += elapsedUs;
                timingMaxTickUs = std::max(timingMaxTickUs, elapsedUs);
                reply(out, {{"type", "advanced"},
                            {"tick", workerTick(session)},
                            {"quality", session.movie->stageQuality->token()},
                            {"simulationFrameSequence",
                             QString::number(session.simulationFrameSequence)},
                            {"paused", session.paused &&
                                       session.pauseReason != PauseReason::Game}});
                sendSoundEvents(out, session);
                reportTiming();
                continue;
            }
            if (name == "frame") {
                const auto previousFrame = session.simulationFrameSequence;
                QElapsedTimer operationTimer;
                operationTimer.start();
                session.advanceFrames(1);
                sendFullScreenRequest();
                const auto elapsedUs = operationTimer.nsecsElapsed() / 1000;
                ++timingTicks;
                timingFrames += session.simulationFrameSequence - previousFrame;
                timingTickUs += elapsedUs;
                timingMaxTickUs = std::max(timingMaxTickUs, elapsedUs);
                reply(out, {{"type", "advanced"},
                            {"tick", workerTick(session)},
                            {"quality", session.movie->stageQuality->token()},
                            {"simulationFrameSequence",
                             QString::number(session.simulationFrameSequence)},
                            {"paused", session.paused &&
                                       session.pauseReason != PauseReason::Game}});
                sendSoundEvents(out, session);
                reportTiming();
                continue;
            }
            if (name == "render") {
                QElapsedTimer operationTimer;
                operationTimer.start();
                renderFrame();
                const auto elapsedUs = operationTimer.nsecsElapsed() / 1000;
                ++timingRenders;
                timingRenderUs += elapsedUs;
                timingMaxRenderUs = std::max(timingMaxRenderUs, elapsedUs);
                reportTiming();
                continue;
            }
            if (name == "pause") {
                session.pause(PauseReason::Game);
                reply(out, {{"type", "paused"}});
                continue;
            }
            if (name == "resume") {
                session.resume();
                reply(out, {{"type", "running"}});
                continue;
            }
            if (name == "focus") {
                session.setFocus(command["focused"].toBool());
                reply(out, {{"type", "focus"}, {"focused", session.focused}});
                continue;
            }
            if (name == "debug-state") {
                reply(out, { {"type", "debug-state"},
                             {"tick", workerTick(session)},
                             {"digest", QString::fromLatin1(session.debugStateDigest())},
                             {"scalars", session.debugScalarState()} });
                continue;
            }
            if (name == "resize") {
                const auto width = std::clamp(command["width"].toInt(), 1, 4096);
                const auto height = std::clamp(command["height"].toInt(), 1, 4096);
                const auto physicalSize = workerViewportForScale({width, height}, scaleFactor);
                if (physicalSize.isEmpty()) {
                    reply(out, {{"type", "error"}, {"message", "invalid physical resolution"}});
                    continue;
                }
                session.resolution = physicalSize;
                reply(out, {{"type", "resized"},
                            {"width", physicalSize.width()},
                            {"height", physicalSize.height()}});
                continue;
            }
            if (name == "quality") {
                const auto quality =
                    StageQuality::parse(command["quality"].toString());
                if (!session.movie || !quality) {
                    reply(out, {{"type", "error"},
                                {"message", "invalid stage quality"}});
                    continue;
                }
                session.movie->stageQuality->set(*quality);
                reply(out, {{"type", "quality"},
                            {"quality", session.movie->stageQuality->token()}});
                continue;
            }
            if (name == "goto") {
                if (!session.gotoLabel(command["label"].toString(), command["play"].toBool()))
                    reply(out, {{"type", "error"}, {"message", "unknown frame label"}});
                else {
                    sendSoundEvents(out, session);
                    reply(out, {{"type", "navigated"}, {"tick", workerTick(session)},
                                {"frame", QString::number(session.tick + 1)},
                                {"paused", session.paused &&
                                           session.pauseReason != PauseReason::Game}});
                }
                continue;
            }
            if (name == "trace") {
                const auto what = command["what"].toString(QStringLiteral("opcodes"));
                const bool on = command["on"].toBool(true);
                if (what == "opcodes" || what == "avm1")
                    session.avm1TraceOpcodesRuntime = on;
                else if (what == "display")
                    // The reference worker's `display` branch
                    // (../RuffleTrace/core/examples/avm1_debug_worker.rs:542) turns
                    // `logger::display_place_enable()` on; an off step stays a no-op
                    // there too, and its log records the gate has no off verb.
                    session.avm1TraceDisplayRuntime = on;
                reply(out, {{"type","traced"},{"what",what},{"on",on}});
                continue;
            }
            if (name == "input-record") {
                session.inputRecordPath = command["path"].toString();
                reply(out, {{"type", "input-recording"},
                            {"active", !session.inputRecordPath.isEmpty()},
                            {"path", session.inputRecordPath}});
                continue;
            }
            if (name == "input") {
                const auto event = command["event"].toString();
                // The probe protocol keeps the reference worker behavior
                // (../RuffleTrace/core/examples/avm1_debug_worker.rs:582-591 emits
                // `TextInput` for press AND release of a printable token). The GUI
                // sends text as a separate `text:` command and marks its `key:`
                // identity events text-free, matching desktop/src/app.rs:283-297.
                const QPointF inputPoint(command["x"].toDouble(), command["y"].toDouble());
                const auto point = command["physicalPixels"].toBool()
                                       ? inputPoint
                                       : workerInputPointForScale(inputPoint, scaleFactor);
                const auto pressed = command["pressed"].toBool();
                const auto modifiers = command["modifiers"].toInt();
                const auto hasTextInput = command.contains("textinput")
                                              ? command["textinput"].toBool()
                                              : true;
                session.enqueueInput({event, point.x(), point.y(), pressed, modifiers,
                                      hasTextInput});
                // Adobe dispatches a button transition's action list after
                // the state change. Consume input on arrival instead of
                // leaving it behind the next movie-frame timer tick.
                session.advance(0.);
                sendFullScreenRequest();
                sendSoundEvents(out, session);
                if (event != "mousemove" || !session.inputRecordPath.isEmpty())
                    reply(out, {{"type", "input-accepted"},
                                {"quality", session.movie->stageQuality->token()},
                                {"frame", QString::number(session.simulationFrameSequence)},
                                {"event", event},
                                {"x", point.x()},
                                {"y", point.y()},
                                {"pressed", pressed},
                                {"modifiers", modifiers},
                                {"textinput", hasTextInput}});
                continue;
            }
            if (name == "replay") {
                session.loadInputReplay(command["path"].toString());
                reply(out, {{"type", "replay-loaded"},
                            {"events", int(session.replayQueue.size())}});
                continue;
            }
            if (name == "save") {
                session.pause(PauseReason::Game);
                session.save(command["path"].toString());
                reply(out, {{"type", "saved"}});
                continue;
            }
            if (name == "restore") {
                session.restore(command["path"].toString());
                reply(out, {{"type", "restored"}, {"tick", workerTick(session)}});
                renderFrame();
                sendSoundEvents(out, session);
                continue;
            }
            if (name == "routeSlot") {
                const auto slot = command["slot"].toInt();
                if (slot < 1 || slot > 6) {
                    reply(out, {{"type", "error"},
                                {"message", "route slot must be between 1 and 6"}});
                    continue;
                }
                selectedRouteSlot = slot;
                reply(out, {{"type", "route-slot"}, {"slot", selectedRouteSlot}});
                continue;
            }
            if (name == "saveRoute") {
                auto path = command["path"].toString();
                if (path.isEmpty()) {
                    const auto fileName = QFileInfo(session.movie->path).fileName() + "." +
                                          QString::number(selectedRouteSlot) + ".route.json";
                    path = QDir(routeDirectory).filePath(fileName);
                }
                if (!QDir().mkpath(QFileInfo(path).absolutePath()))
                    fail("Cannot create the probe-route directory");
                const auto checkpointText = command["checkpointJson"].toString();
                QJsonParseError checkpointError;
                const auto checkpointDocument =
                    QJsonDocument::fromJson(checkpointText.toUtf8(), &checkpointError);
                if (checkpointError.error != QJsonParseError::NoError ||
                    !checkpointDocument.isObject() ||
                    checkpointDocument.object()["format"] != "NativeSwfRunner.probe-route" ||
                    checkpointDocument.object()["version"].toInt() != 1 ||
                    checkpointDocument.object()["swf"].toString() != sourcePath ||
                    !session.movie ||
                    checkpointDocument.object()["swfSha256"].toString().toLatin1() !=
                        session.movie->hash)
                    fail("Invalid portable probe route");
                const auto payload = checkpointText.toUtf8();
                if (payload.size() > 20 * 1024 * 1024)
                    fail("Portable probe route is too large");
                QSaveFile output(path);
                if (!output.open(QIODevice::WriteOnly) || output.write(payload) != payload.size() ||
                    !output.commit())
                    fail("Cannot write portable probe route");
                reply(out, {{"type", "route-saved"},
                            {"path", QFileInfo(path).absoluteFilePath()},
                            {"slot", selectedRouteSlot},
                            {"tick", workerTick(session)},
                            {"simulationFrameSequence",
                             QString::number(session.simulationFrameSequence)}});
                continue;
            }
            if (name == "stateSlot") {
                const auto slot = command["slot"].toInt();
                if (slot < 1 || slot > 6) {
                    reply(out, {{"type", "error"},
                                {"message", "state slot must be between 1 and 6"}});
                    continue;
                }
                selectedStateSlot = slot;
                reply(out, {{"type", "state-slot"}, {"slot", selectedStateSlot}});
                continue;
            }
            if (name == "saveState") {
                auto path = command["path"].toString();
                if (path.isEmpty()) {
                    const auto fileName = QFileInfo(session.movie->path).fileName() + "." +
                                          QString::number(selectedStateSlot) + ".sav";
                    path = QDir(stateDirectory).filePath(fileName);
                }
                if (!QDir().mkpath(QFileInfo(path).absolutePath()))
                    fail("Cannot create the save-state directory");
                const auto previouslyPaused = session.paused;
                const auto previousPauseReason = session.pauseReason;
                session.pause(PauseReason::Game);
                try {
                    session.save(path);
                } catch (...) {
                    session.paused = previouslyPaused;
                    session.pauseReason = previousPauseReason;
                    throw;
                }
                session.paused = previouslyPaused;
                session.pauseReason = previousPauseReason;
                reply(out, {{"type", "state-saved"},
                            {"path", QFileInfo(path).absoluteFilePath()},
                            {"slot", selectedStateSlot},
                            {"tick", workerTick(session)},
                            {"simulationFrameSequence",
                             QString::number(session.simulationFrameSequence)}});
                continue;
            }
            reply(out, {{"type", "error"}, {"message", "unknown command"}});
        }
        return 0;
    } catch (const std::exception &error) {
        QTextStream(stderr) << error.what() << '\n';
        return 1;
    }
}

} // namespace nsr
