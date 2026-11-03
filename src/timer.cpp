#include "timer.h"

#include <algorithm>
#include <cmath>

namespace nsr {

TimerScheduler::Id TimerScheduler::schedule(double delay, bool repeat, Callback callback) {
    if (!callback || !std::isfinite(delay) || delay < 0.)
        return 0;
    const auto id = nextId++;
    timers.push_back({id, delay, std::max(delay, 1e-9), repeat, std::move(callback), false});
    return id;
}

void TimerScheduler::cancel(Id id) {
    for (auto &timer : timers)
        if (timer.id == id)
            timer.cancelled = true;
}

void TimerScheduler::advance(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.)
        return;
    seconds = std::min(seconds, 1.);
    size_t callbacks = 0;
    for (auto &timer : timers) {
        if (timer.cancelled)
            continue;
        timer.remaining -= seconds;
        while (timer.remaining <= 0. && !timer.cancelled && callbacks++ < 1000) {
            timer.callback();
            if (!timer.repeat)
                timer.cancelled = true;
            else
                timer.remaining += timer.interval;
        }
    }
    timers.erase(std::remove_if(timers.begin(), timers.end(),
                                [](const Timer &timer) { return timer.cancelled; }),
                 timers.end());
}

void TimerScheduler::clear() {
    timers.clear();
}

} // namespace nsr
