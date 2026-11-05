#include "worker_client.h"

#include <QCoreApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>

namespace nsr {

WorkerClient::WorkerClient() {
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
                    pending.clear();
                    return;
                }
                if (pending.size() < newline + 1 + length)
                    return;
                const auto image = QImage::fromData(pending.mid(newline + 1, length), "PNG");
                pending.remove(0, newline + 1 + length);
                if (!image.isNull() && frameHandler)
                    frameHandler(image, pendingTick);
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
                process.write(QJsonDocument({{"command", "negotiate"}, {"frames", "png-binary"}})
                                  .toJson(QJsonDocument::Compact));
                process.write("\n");
            }
            if (type == "frame") {
                bool ok = false;
                pendingTick = object["tick"].toString().toULongLong(&ok);
                if (!ok)
                    pendingTick = 0;
            } else if (type == "sound" && soundHandler) {
                soundHandler(object);
            } else if (statusHandler)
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

void WorkerClient::start(const QString &workerExecutable, const QString &swfPath,
                         FrameHandler frame, StatusHandler status, SoundHandler sound) {
    stop();
    frameHandler = std::move(frame);
    statusHandler = std::move(status);
    soundHandler = std::move(sound);
    this->workerExecutable = workerExecutable;
    this->swfPath = swfPath;
    exitedUnexpectedly = false;
    pending.clear();
    pendingTick = 0;
    process.start(workerExecutable, {"--worker", swfPath});
}

void WorkerClient::restart() {
    if (workerExecutable.isEmpty() || swfPath.isEmpty())
        return;
    auto frame = frameHandler;
    auto status = statusHandler;
    auto sound = soundHandler;
    start(workerExecutable, swfPath, std::move(frame), std::move(status), std::move(sound));
}

void WorkerClient::send(const QJsonObject &command) {
    if (!running())
        return;
    process.write(QJsonDocument(command).toJson(QJsonDocument::Compact));
    process.write("\n");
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
    pending.clear();
    exitedUnexpectedly = false;
}

bool WorkerClient::running() const {
    return process.state() != QProcess::NotRunning;
}

} // namespace nsr
