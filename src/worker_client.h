#pragma once

#include "worker_frame.h"

#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QProcess>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>

namespace nsr {

inline constexpr double workerRenderTickLagTolerance = 1. / 60.;

/** Return the GUI sampling interval for the SWF's requested playback rate. */
inline constexpr int playbackTimerIntervalMs(double frameRate, double speed) {
    if (!(frameRate > 0.) || !(speed > 0.))
        return 16;
    const auto interval = 1000. / (frameRate * speed);
    if (!(interval > 0.))
        return 1;
    if (interval >= std::numeric_limits<int>::max())
        return std::numeric_limits<int>::max();
    return std::max(1, int(interval));
}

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

/** Cap accumulated wall time to one simulation frame under worker backpressure. */
inline constexpr double workerCappedPendingTickSeconds(double pendingTickSeconds,
                                                       double elapsedSeconds,
                                                       double frameRate,
                                                       double speed) {
    if (!(frameRate > 0.) || !(speed > 0.))
        return 0.;
    const auto oneFrame = 1. / (frameRate * speed);
    if (!(oneFrame > 0.))
        return 0.;
    return std::min(oneFrame, std::max(0., pendingTickSeconds) +
                                  std::max(0., elapsedSeconds));
}

enum class WorkerDispatch {
    None,
    Tick,
    Render,
};

/**
 * Choose the next worker command from simulation debt and pending frames.
 * @param renderAfterSimulationStep Whether a completed tick advanced simulation frames.
 * @param renderRequested Whether input asked for an immediate presentation.
 * @param pendingSeconds Accumulated wall time awaiting simulation.
 * @param frameRate Movie frames per second.
 * @param speed Playback speed multiplier.
 * @param tickInFlight Whether a tick reply is outstanding.
 * @param renderInFlight Whether a frame reply is outstanding.
 * @return The command to dispatch, or None while a reply is in flight or nothing is due.
 * @remarks A render owed by a completed tick outranks the next due tick. Pending wall time is
 *          capped to one frame, so overload slows playback rather than building an unbounded
 *          stale-frame backlog. An input-only render request stays behind a due tick so a stream
 *          of mouse moves cannot starve simulation.
 */
inline constexpr WorkerDispatch workerNextDispatch(bool renderAfterSimulationStep,
                                                   bool renderRequested,
                                                   double pendingSeconds,
                                                   double frameRate,
                                                   double speed,
                                                   bool tickInFlight,
                                                   bool renderInFlight) {
    if (tickInFlight || renderInFlight)
        return WorkerDispatch::None;
    if (renderAfterSimulationStep)
        return WorkerDispatch::Render;
    const auto interval = workerSimulationStepSeconds(pendingSeconds, frameRate, speed);
    if (interval > 0. && pendingSeconds + 1e-9 >= interval)
        return WorkerDispatch::Tick;
    if (renderRequested)
        return WorkerDispatch::Render;
    return WorkerDispatch::None;
}

class WorkerClient {
  public:
    using FrameHandler = std::function<void(const QImage &, uint64_t, uint16_t)>;
    using StatusHandler = std::function<void(const QString &)>;
    using SoundHandler = std::function<void(const QJsonObject &)>;
    using InputAcceptedHandler = std::function<void(const QJsonObject &)>;

    WorkerClient();
    ~WorkerClient();
    void start(const QString &workerExecutable, const QString &swfPath, FrameHandler frame,
               StatusHandler status, SoundHandler sound = {}, bool compileNative = true,
               double scaleFactor = 0., std::optional<QString> stateFile = std::nullopt,
               std::optional<QString> stateDirectory = std::nullopt,
               std::optional<QString> inputRecordPath = std::nullopt,
               InputAcceptedHandler inputAccepted = {});
    void send(const QJsonObject &command);
    /** Change the worker's live input-recording target, including after a stop. */
    void setInputRecordingPath(const QString &path);
    /** Gate GUI-driven ticks/renders without changing the worker's AVM pause state. */
    void setPlaybackEnabled(bool enabled);
    void advance(double seconds, double speed, double frameRate);
    void requestRender();
    /** Advance exactly one movie frame and present it while GUI playback is paused. */
    bool stepFrame();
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
    InputAcceptedHandler inputAcceptedHandler;
    QByteArray pending;
    QByteArray pendingStandardError;
    bool captureStandardError = false;
    WorkerFrameFormat frameFormat = WorkerFrameFormat::Png;
    WorkerFrameFormat pendingFrameFormat = WorkerFrameFormat::Png;
    int pendingFrameWidth = 0;
    int pendingFrameHeight = 0;
    QString negotiatingFormat = QLatin1String(workerPngFrameFormat);
    bool awaitingNegotiation = false;
    uint64_t pendingTick = 0;
    uint16_t pendingPointerButtonTarget = 0;
    uint64_t lastSimulationFrameSequence = 0;
    QString workerExecutable;
    QString swfPath;
    std::optional<QString> stateFileOverride;
    std::optional<QString> stateDirectoryOverride;
    std::optional<QString> inputRecordPathOverride;
    bool exitedUnexpectedly = false;
    bool compileNative = true;
    double scaleFactor = 0.;
    bool tickInFlight = false;
    bool renderInFlight = false;
    bool playbackEnabled = true;
    bool renderRequested = false;
    bool renderAfterSimulationStep = false;
    double pendingTickSeconds = 0.;
    double pendingTickSpeed = 1.;
    double pendingTickFrameRate = 12.;
};

} // namespace nsr
