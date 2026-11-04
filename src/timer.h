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

    Id schedule(double delay, bool repeat, Callback callback);
    void cancel(Id id);
    void advance(double seconds);
    void clear();
    QJsonArray snapshot() const;
    void restoreSnapshot(const QJsonArray &state);

  private:
    struct Timer {
        Id id = 0;
        double remaining = 0;
        double interval = 0;
        bool repeat = false;
        Callback callback;
        Id callbackToken = 0;
        bool cancelled = false;
    };
    std::vector<Timer> timers;
    Id nextId = 1;
};

} // namespace nsr
