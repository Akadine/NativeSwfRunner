#pragma once

#include <QImage>
#include <QJsonObject>
#include <QProcess>
#include <functional>

namespace nsr {

class WorkerClient {
  public:
    using FrameHandler = std::function<void(const QImage &, uint64_t)>;
    using StatusHandler = std::function<void(const QString &)>;
    using SoundHandler = std::function<void(const QJsonObject &)>;

    WorkerClient();
    ~WorkerClient();
    void start(const QString &workerExecutable, const QString &swfPath, FrameHandler frame,
               StatusHandler status, SoundHandler sound = {});
    void send(const QJsonObject &command);
    void stop();
    void restart();
    bool running() const;
    bool needsRestart() const {
        return exitedUnexpectedly;
    }

  private:
    QProcess process;
    FrameHandler frameHandler;
    StatusHandler statusHandler;
    SoundHandler soundHandler;
    QByteArray pending;
    uint64_t pendingTick = 0;
    QString workerExecutable;
    QString swfPath;
    bool exitedUnexpectedly = false;
};

} // namespace nsr
