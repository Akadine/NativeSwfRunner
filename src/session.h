#pragma once
#include "avm2.h"
#include "movie.h"
#include "timer.h"
#include <QHash>
#include <QJsonObject>
#include <QImage>
#include <chrono>
#include <deque>
namespace nsr {
struct InputEvent {
    QString type;
    int x = 0;
    int y = 0;
    bool pressed = false;
    int modifiers = 0;
};
enum class PauseReason { Startup, Runner, Game, Unsupported };
class Session {
  public:
    std::unique_ptr<Movie> movie;
    std::unique_ptr<NativeCompiler> compiler;
    CompileResult compilation;
    uint64_t tick = 0;
    double speed = 1;
    QSize resolution{650, 550};
    bool paused = true, playable = false;
    // True when a validated SWF-specific serialized method plan was loaded
    // before compiling the current runtime. Assets always come from movie.
    bool compilationPlanLoaded = false;
    bool focused = true;
    std::chrono::steady_clock::time_point executionStart{};
    bool pointerPressed = false;
    uint16_t pointerButtonTarget = 0;
    uint16_t pressedButtonTarget = 0;
    PauseReason pauseReason = PauseReason::Startup;
    // Stable capability label used by the launcher, worker protocol, and
    // external corpus scanner. It distinguishes a usable runtime from a
    // renderable timeline that cannot execute gameplay.
    QString capabilityState() const;
    void open(const QString &path);
    void close();
    QImage renderFrame(QSize size, int asset = -1) const;
    void advance(double seconds);
    bool gotoLabel(const QString &label, bool play = false);
    void enqueueInput(InputEvent event) {
        if (input.size() >= 1024)
            input.pop_front();
        input.push_back(std::move(event));
    }
    TimerScheduler::Id scheduleTimer(double delay, bool repeat, TimerScheduler::Callback callback) {
        return timers.schedule(delay, repeat, std::move(callback));
    }
    void cancelTimer(TimerScheduler::Id id) {
        timers.cancel(id);
    }
    std::deque<InputEvent> takeInput() {
        auto events = std::move(input);
        input.clear();
        return events;
    }
    void pause(PauseReason reason = PauseReason::Runner) {
        paused = true;
        pauseReason = reason;
    }
    void resume() {
        paused = false;
        pauseReason = PauseReason::Runner;
    }
    void setFocus(bool value) {
        focused = value;
    }
    void save(const QString &path) const;
    void restore(const QString &path);
    AvmValue avm2GlobalProperty(size_t runtime, const QString &name) const;
    AvmValue avm1GlobalProperty(const QString &name) const;
    QByteArray debugStateDigest() const;
    QJsonObject debugScalarState() const;
    std::vector<SoundEvent> takeSoundEvents();
    std::optional<long long> firstOpcodeLookupMs() const;
    // Execute the portable subset of AVM1 records used by frame, clip, and
    // button actions. Event binding supplies the record group at dispatch time.
    bool executeActionRecords(const QVector<ActionRecord> &records);
    bool dispatchClipActions(uint32_t mask, int keyCode = -1);

  private:
    void refreshBoundTimeline(uint64_t frame);
    bool runFrameScript(uint64_t frame);
    void queueFrameSounds(uint64_t frame);
    void queueButtonSounds(uint16_t buttonId, int transition);
    double fractional = 0;
    std::deque<InputEvent> input;
    QHash<QString, AvmValue> avm1Globals;
    std::vector<std::unique_ptr<Avm2Interpreter>> avm2Runtimes;
    std::vector<SoundEvent> timelineSoundEvents;
    QHash<QString, TimelineRenderOverride> timelineFrameOverrides;
    TimerScheduler timers;
    mutable uint64_t profileFrameCount = 0;
    mutable uint64_t profileRenderCount = 0;
};
} // namespace nsr
