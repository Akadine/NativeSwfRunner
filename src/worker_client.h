#pragma once

#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QProcess>
#include <algorithm>
#include <functional>

namespace nsr {

inline constexpr double workerRenderTickLagTolerance = 1. / 60.;

// Retained for diagnostic callers; playback no longer drops renders when late.
inline constexpr bool workerSimulationIsBehind(double pendingTickSeconds) {
    return pendingTickSeconds > workerRenderTickLagTolerance;
}

/** Limit catch-up requests to one movie frame. */
inline constexpr double workerCatchUpFrameStepSeconds(double pendingTickSeconds,
                                                      double frameRate,
                                                      double speed) {
    if (pendingTickSeconds <= 0. || frameRate <= 0. || speed <= 0.)
        return 0.;
    const auto oneFrame = 1. / (frameRate * speed);
    return std::min(pendingTickSeconds, oneFrame);
}

/** Return the wall-clock interval that advances one movie frame at the selected speed. */
inline constexpr double workerSimulationStepSeconds(double pendingTickSeconds,
                                                    double frameRate,
                                                    double speed) {
    if (pendingTickSeconds <= 0. || frameRate <= 0. || speed <= 0.)
        return 0.;
    // Speed scales the wall-clock interval needed to advance one movie frame.
    return 1. / (frameRate * speed);
}

/** Consume accumulated wall time; Session advances each elapsed movie frame. */
inline constexpr double workerCatchUpStepSeconds(double pendingTickSeconds) {
    if (pendingTickSeconds <= 0.)
        return 0.;
    return pendingTickSeconds;
}

class WorkerClient {
  public:
    using FrameHandler = std::function<void(const QImage &, uint64_t)>;
    using StatusHandler = std::function<void(const QString &)>;
    using SoundHandler = std::function<void(const QJsonObject &)>;

    WorkerClient();
    ~WorkerClient();
    void start(const QString &workerExecutable, const QString &swfPath, FrameHandler frame,
               StatusHandler status, SoundHandler sound = {}, bool compileNative = true);
    void send(const QJsonObject &command);
    void advance(double seconds, double speed, double frameRate);
    void requestRender();
    bool dispatchIfIdle();
    void stop();
    void restart();
    bool running() const;
    bool busy() const {
        return tickInFlight || renderInFlight;
    }
    bool needsRestart() const {
        return exitedUnexpectedly;
    }

  private:
    void drainStandardError();
    QProcess process;
    FrameHandler frameHandler;
    StatusHandler statusHandler;
    SoundHandler soundHandler;
    QByteArray pending;
    QByteArray pendingStandardError;
    bool captureStandardError = false;
    uint64_t pendingTick = 0;
    uint64_t lastSimulationFrameSequence = 0;
    QString workerExecutable;
    QString swfPath;
    bool exitedUnexpectedly = false;
    bool compileNative = true;
    bool tickInFlight = false;
    bool renderInFlight = false;
    bool renderRequested = false;
    bool renderAfterSimulationStep = false;
    double pendingTickSeconds = 0.;
    double pendingTickSpeed = 1.;
    double pendingTickFrameRate = 12.;
};

} // namespace nsr
