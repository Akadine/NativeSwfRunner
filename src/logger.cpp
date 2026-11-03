#include "logger.h"

#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace nsr {

struct Logger::State {
    std::mutex mutex;
    LogLevel minimum = LogLevel::Info;
    Sink sink;
    std::ofstream file;
};

Logger::Logger(std::shared_ptr<State> state, std::string scope)
    : state(std::move(state)), scope(std::move(scope)) {}

Logger Logger::global() {
    static auto state = std::make_shared<State>();
    return {state, {}};
}

Logger Logger::scoped(std::string child) const {
    if (scope.empty())
        return {state, std::move(child)};
    auto combined = scope;
    if (!child.empty())
        combined += "." + child;
    return {state, std::move(combined)};
}

const char *logLevelName(LogLevel level) {
    switch (level) {
    case LogLevel::None:
        return "NONE";
    case LogLevel::Info:
        return "INFO";
    case LogLevel::Warn:
        return "WARN";
    case LogLevel::Debug:
        return "DEBUG";
    case LogLevel::Error:
        return "ERROR";
    case LogLevel::Fatal:
        return "FATAL";
    }
    return "UNKNOWN";
}

void Logger::setMinimum(LogLevel level) const {
    std::lock_guard lock(state->mutex);
    state->minimum = level;
}

void Logger::setSink(Sink sink) const {
    std::lock_guard lock(state->mutex);
    state->sink = std::move(sink);
}

bool Logger::setFile(const std::string &path) const {
    std::lock_guard lock(state->mutex);
    state->file.close();
    state->file.open(path, std::ios::out | std::ios::app);
    return state->file.good();
}

void Logger::closeFile() const {
    std::lock_guard lock(state->mutex);
    state->file.close();
}

void Logger::log(LogLevel level, std::string message) const {
    Sink sink;
    std::ofstream *file = nullptr;
    {
        std::lock_guard lock(state->mutex);
        if ((state->minimum == LogLevel::None && level != LogLevel::Fatal) ||
            (level != LogLevel::Fatal && int(level) < int(state->minimum)))
            return;
        sink = state->sink;
        if (state->file.is_open())
            file = &state->file;
        const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        std::tm local{};
        localtime_r(&now, &local);
        if (file)
            *file << std::put_time(&local, "%Y-%m-%d %H:%M:%S") << " [" << logLevelName(level)
                  << "]" << (scope.empty() ? "" : " [" + scope + "]") << ' ' << message << '\n';
        if (file)
            file->flush();
    }
    if (sink)
        sink({level, scope, std::move(message)});
}

[[noreturn]] void Logger::fatal(std::string message) const {
    log(LogLevel::Fatal, message);
    throw std::runtime_error(std::move(message));
}

} // namespace nsr
