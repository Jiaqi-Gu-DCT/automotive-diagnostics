#pragma once

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

namespace diagnet {

enum class LogLevel { Trace = 0, Debug, Info, Warn, Error, Fatal };

class Logger {
public:
    static Logger& instance();

    void setLevel(LogLevel level) { level_.store(static_cast<int>(level)); }
    bool enabled(LogLevel level) const { return static_cast<int>(level) >= level_.load(); }

    template <typename... Args>
    void log(LogLevel level, const char* file, int line, const char* format, Args&&... args) {
        if (!enabled(level)) {
            return;
        }
        char message[2048]{};
        if constexpr (sizeof...(Args) == 0) {
            std::snprintf(message, sizeof(message), "%s", format);
        } else {
            std::snprintf(message, sizeof(message), format, std::forward<Args>(args)...);
        }
        write(level, file, line, message);
    }

private:
    void write(LogLevel level, const char* file, int line, const char* message);

    std::atomic<int> level_{static_cast<int>(LogLevel::Info)};
    std::mutex mutex_;
};

} // namespace diagnet

#define LOG_TRACE(...) ::diagnet::Logger::instance().log(::diagnet::LogLevel::Trace, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_DEBUG(...) ::diagnet::Logger::instance().log(::diagnet::LogLevel::Debug, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_INFO(...) ::diagnet::Logger::instance().log(::diagnet::LogLevel::Info, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_WARN(...) ::diagnet::Logger::instance().log(::diagnet::LogLevel::Warn, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_ERROR(...) ::diagnet::Logger::instance().log(::diagnet::LogLevel::Error, __FILE__, __LINE__, __VA_ARGS__)
#define LOG_FATAL(...) ::diagnet::Logger::instance().log(::diagnet::LogLevel::Fatal, __FILE__, __LINE__, __VA_ARGS__)
