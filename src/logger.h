#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "diagnostic_gates.h"

namespace nsr {

enum class LogLevel { Debug, Info, Warn, Error, Fatal, None };

struct LogRecord {
    LogLevel level;
    std::string scope;
    std::string message;
};

class Logger {
  public:
    using Sink = std::function<void(const LogRecord &)>;

    static Logger global();
    Logger scoped(std::string scope) const;

    void setMinimum(LogLevel level) const;
    void setSink(Sink sink) const;
    bool setFile(const std::string &path) const;
    void closeFile() const;

    void log(LogLevel level, std::string message) const;
    void info(std::string message) const {
        log(LogLevel::Info, std::move(message));
    }
    void warn(std::string message) const {
        log(LogLevel::Warn, std::move(message));
    }
    void debug(std::string message) const {
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
        log(LogLevel::Debug, std::move(message));
#else
        (void)message;
#endif
    }
    void error(std::string message) const {
        log(LogLevel::Error, std::move(message));
    }
    [[noreturn]] void fatal(std::string message) const;

  private:
    struct State;
    std::shared_ptr<State> state;
    std::string scope;
    Logger(std::shared_ptr<State> state, std::string scope);
};

const char *logLevelName(LogLevel level);

} // namespace nsr
