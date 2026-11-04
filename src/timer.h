#pragma once

#include <cstdint>
#include <functional>
#include <QJsonArray>
#include <vector>

namespace nsr {

class TimerScheduler {
  public:
    using Id = uint64_t;
    using Callback = std::function<void()>;
    using CallbackFactory = std::function<Callback(const QString &)>;

    Id schedule(double delay, bool repeat, Callback callback);
    Id scheduleNamed(double delay, bool repeat, QString descriptor, Callback callback);
    void cancel(Id id);
    void advance(double seconds);
    void clear();
    QJsonArray snapshot() const;
    void restoreSnapshot(const QJsonArray &state);
    void restoreSnapshot(const QJsonArray &state, CallbackFactory factory);

  private:
    struct Timer {
        Id id = 0;
        double remaining = 0;
        double interval = 0;
        bool repeat = false;
        Callback callback;
        Id callbackToken = 0;
        QString descriptor;
        bool cancelled = false;
    };
    std::vector<Timer> timers;
    Id nextId = 1;
};

} // namespace nsr
