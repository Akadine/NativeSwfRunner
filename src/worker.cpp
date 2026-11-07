#include "worker.h"

#include "artifact.h"
#include "logger.h"
#include "session.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDataStream>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>
#include <algorithm>

namespace nsr {

static void reply(QTextStream &out, const QJsonObject &object) {
    out << QJsonDocument(object).toJson(QJsonDocument::Compact) << '\n';
    out.flush();
}

static void sendFrame(const QByteArray &png) {
    QFile output;
    if (!output.open(stdout, QIODevice::WriteOnly, QFileDevice::DontCloseHandle))
        return;
    output.write(QByteArray("@FRAME ") + QByteArray::number(png.size()) + '\n');
    output.write(png);
    output.flush();
}

static void sendSoundEvents(QTextStream &out, Session &session) {
    for (const auto &event : session.takeSoundEvents())
        reply(out, {{"type", "sound"},
                    {"action", event.action},
                    {"asset", int(event.assetId)},
                    {"position", event.position},
                    {"volume", event.volume},
                    {"pan", event.pan}});
}

int runWorker(int argc, char **argv) {
    if (argc < 3)
        return 2;
    try {
        auto logger = Logger::global();
        logger.setMinimum(LogLevel::Debug);
        logger.setSink([](const LogRecord &record) {
            QTextStream error(stderr);
            error << '[' << logLevelName(record.level) << ']';
            if (!record.scope.empty())
                error << " [" << QString::fromStdString(record.scope) << ']';
            error << ' ' << QString::fromStdString(record.message) << '\n';
            error.flush();
        });
        Session session;
        session.open(QString::fromLocal8Bit(argv[2]));
        const auto artifact = GameArtifactManager().inspect(QString::fromLocal8Bit(argv[2]));
        QTextStream in(stdin), out(stdout);
        reply(out, {{"type", "ready"},
                    {"protocol", 2},
                    {"frames", "png-binary"},
                    {"playable", session.playable},
                    {"capability", session.capabilityState()},
                    {"compilationPlan", artifact.codeCurrent},
                    {"width", 650},
                    {"height", 550}});
        const auto renderFrame = [&session, &out] {
            QImage image = session.movie->render(session.tick, session.resolution);
            QByteArray encoded;
            QBuffer buffer(&encoded);
            buffer.open(QIODevice::WriteOnly);
            image.save(&buffer, "PNG");
            reply(out, {{"type", "frame"}, {"tick", QString::number(session.tick)}});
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
                if (command["frames"].toString() != "png-binary") {
                    reply(out, {{"type", "error"}, {"message", "unsupported frame format"}});
                    continue;
                }
                reply(out, {{"type", "negotiated"}, {"frames", "png-binary"}});
                continue;
            }
            if (name == "tick") {
                session.advance(command["seconds"].toDouble());
                renderFrame();
                sendSoundEvents(out, session);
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
            if (name == "resize") {
                const auto width = std::clamp(command["width"].toInt(), 1, 4096);
                const auto height = std::clamp(command["height"].toInt(), 1, 4096);
                session.resolution = {width, height};
                reply(out, {{"type", "resized"}, {"width", width}, {"height", height}});
                continue;
            }
            if (name == "goto") {
                if (!session.gotoLabel(command["label"].toString(), command["play"].toBool()))
                    reply(out, {{"type", "error"}, {"message", "unknown frame label"}});
                else
                    reply(out, {{"type", "navigated"}, {"tick", QString::number(session.tick)},
                                {"paused", session.paused}});
                continue;
            }
            if (name == "input") {
                session.enqueueInput({command["event"].toString(), command["x"].toInt(),
                                      command["y"].toInt(), command["pressed"].toBool(),
                                      command["modifiers"].toInt()});
                reply(out, {{"type", "input-accepted"}});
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
                reply(out, {{"type", "restored"}, {"tick", QString::number(session.tick)}});
                renderFrame();
                sendSoundEvents(out, session);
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
