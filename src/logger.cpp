#include "diagnet/logger.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <thread>

namespace diagnet {

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

void Logger::write(LogLevel level, const char* file, int line, const char* message) {
    static constexpr const char* kNames[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"};
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()) % 1000;

    std::tm local{};
    localtime_r(&time, &local);
    char timestamp[32]{};
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &local);

    std::lock_guard<std::mutex> lock(mutex_);
    std::fprintf(stderr, "%s.%03d [%s] [thread %zu] %s:%d - %s\n",
                 timestamp, static_cast<int>(milliseconds.count()), kNames[static_cast<int>(level)],
                 std::hash<std::thread::id>{}(std::this_thread::get_id()), file, line, message);
    if (level == LogLevel::Fatal) {
        std::fflush(stderr);
        std::abort();
    }
}

} // namespace diagnet
