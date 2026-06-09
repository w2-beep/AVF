// Logger — minimal category-based logger. Output is written through a
// user-installable sink; default sink writes to stderr.
#pragma once

#include <cstdio>
#include <functional>
#include <string>

namespace avf {

enum class LogLevel : int {
    Trace = 0,
    Debug,
    Info,
    Warn,
    Error,
    Off,
};

struct LogRecord {
    LogLevel    level;
    const char* category;
    const char* file;
    int         line;
    const char* func;
    std::string message;
};

class Logger {
 public:
    using Sink = std::function<void(const LogRecord&)>;

    static Logger& instance();

    void set_sink(Sink sink);
    void set_level(LogLevel level) noexcept;
    [[nodiscard]] LogLevel level() const noexcept;

    void log(LogLevel level, const char* category,
             const char* file, int line, const char* func,
             std::string message);

 private:
    Logger();
    Sink     sink_;
    LogLevel level_ = LogLevel::Info;
};

namespace detail {
std::string format_message(const char* fmt, ...);
}  // namespace detail

}  // namespace avf

#define AVF_LOG(avf_lvl_, category, ...)                                         \
    do {                                                                         \
        if (static_cast<int>(avf_lvl_) >=                                        \
            static_cast<int>(::avf::Logger::instance().level())) {               \
            ::avf::Logger::instance().log((avf_lvl_), (category),                \
                __FILE__, __LINE__, static_cast<const char*>(__func__),          \
                ::avf::detail::format_message(__VA_ARGS__));                     \
        }                                                                        \
    } while (0)

#define AVF_TRACE(category, ...) AVF_LOG(::avf::LogLevel::Trace, category, __VA_ARGS__)
#define AVF_DEBUG(category, ...) AVF_LOG(::avf::LogLevel::Debug, category, __VA_ARGS__)
#define AVF_INFO(category,  ...) AVF_LOG(::avf::LogLevel::Info,  category, __VA_ARGS__)
#define AVF_WARN(category,  ...) AVF_LOG(::avf::LogLevel::Warn,  category, __VA_ARGS__)
#define AVF_ERROR(category, ...) AVF_LOG(::avf::LogLevel::Error, category, __VA_ARGS__)
