#include "avf/core/logger.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <vector>

namespace avf {

namespace {

const char* level_label(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
        case LogLevel::Off:   return "OFF  ";
    }
    return "?    ";
}

void default_sink(const LogRecord& rec) {
    static std::mutex stderr_mutex;
    std::lock_guard<std::mutex> lock(stderr_mutex);
    std::fprintf(stderr, "[%s][%s] %s\n",
                 level_label(rec.level),
                 rec.category ? rec.category : "-",
                 rec.message.c_str());
}

}  // namespace

Logger::Logger() : sink_(&default_sink) {}

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::set_sink(Sink sink) { sink_ = std::move(sink); }

void Logger::set_level(LogLevel level) noexcept { level_ = level; }
LogLevel Logger::level() const noexcept { return level_; }

void Logger::log(LogLevel level, const char* category,
                 const char* file, int line, const char* func,
                 std::string message) {
    if (!sink_) return;
    LogRecord rec{level, category, file, line, func, std::move(message)};
    sink_(rec);
}

namespace detail {

std::string format_message(const char* fmt, ...) {
    va_list args1;
    va_start(args1, fmt);
    va_list args2;
    va_copy(args2, args1);

    const int needed = std::vsnprintf(nullptr, 0, fmt, args1);
    va_end(args1);

    if (needed <= 0) {
        va_end(args2);
        return {};
    }

    std::vector<char> buffer(static_cast<size_t>(needed) + 1);
    std::vsnprintf(buffer.data(), buffer.size(), fmt, args2);
    va_end(args2);
    return std::string(buffer.data(), static_cast<size_t>(needed));
}

}  // namespace detail
}  // namespace avf
