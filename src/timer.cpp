#include "timer.h"

#include <algorithm>
#include <cmath>
#include <QJsonObject>
#include <unordered_map>

namespace nsr {
static std::unordered_map<TimerScheduler::Id, TimerScheduler::Callback> callbackRegistry;
static TimerScheduler::Id nextCallbackToken = 1;

TimerScheduler::Id TimerScheduler::schedule(double delay, bool repeat, Callback callback) {
    return scheduleNamed(delay, repeat, {}, std::move(callback));
}

TimerScheduler::Id TimerScheduler::scheduleNamed(double delay, bool repeat, QString descriptor,
                                                  Callback callback) {
    if (!callback || !std::isfinite(delay) || delay < 0.)
        return 0;
    const auto id = nextId++;
    const auto token = nextCallbackToken++;
    callbackRegistry[token] = callback;
    timers.push_back({id, delay, std::max(delay, 1e-9), repeat, std::move(callback), token,
                      std::move(descriptor), false});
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

QJsonArray TimerScheduler::snapshot() const {
    QJsonArray result;
    for (const auto &timer : timers)
        if (!timer.cancelled)
            result.append(QJsonObject{{"id", QString::number(timer.id)},
                                      {"remaining", timer.remaining},
                                      {"interval", timer.interval},
                                      {"repeat", timer.repeat},
                                      {"callbackToken", QString::number(timer.callbackToken)},
                                      {"descriptor", timer.descriptor}});
    return result;
}

void TimerScheduler::restoreSnapshot(const QJsonArray &state) {
    restoreSnapshot(state, {});
}

void TimerScheduler::restoreSnapshot(const QJsonArray &state, CallbackFactory factory) {
    timers.clear();
    nextId = 1;
    for (const auto &value : state) {
        const auto object = value.toObject();
        bool ok = false;
        const auto id = object.value("id").toString().toULongLong(&ok);
        const auto remaining = object.value("remaining").toDouble(-1);
        const auto interval = object.value("interval").toDouble(-1);
        const auto token = object.value("callbackToken").toString().toULongLong();
        const auto descriptor = object.value("descriptor").toString();
        if (!ok || !id || !std::isfinite(remaining) || !std::isfinite(interval) ||
            remaining < 0 || interval <= 0 || !object.value("repeat").isBool())
            continue;
        auto callback = factory && !descriptor.isEmpty() ? factory(descriptor)
                                                         : Callback{};
        if (!callback && callbackRegistry.contains(token))
            callback = callbackRegistry[token];
        if (!callback)
            callback = [] {};
        timers.push_back({id, remaining, interval, object.value("repeat").toBool(),
                          std::move(callback), token, descriptor, false});
        nextId = std::max(nextId, Id(id + 1));
    }
}

} // namespace nsr
