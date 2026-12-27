#pragma once
// Zero-dependency std::format logger and fatal abort for tinyio.
// Formatting is type-erased to VLog/VFatal in logging.cpp and written into a
// stack buffer so call sites stay small and logging allocates zero heap memory.

#include <atomic>
#include <cstdint>
#include <format>
#include <string_view>

#include "tinyio/check.hpp"  // IWYU pragma: keep

namespace tinyio {

enum class LogLevel : std::uint8_t {
    debug = 0,
    info = 1,
    warn = 2,
    error = 3,
    fatal = 4,
    off = 5,
};

// Callback for custom log sinks. `message` borrows a stack buffer (not guaranteed
// null-terminated; copy if retained past the call). Must be thread-safe, noexcept,
// and must not suspend a fiber; recursive TINYIO_LOG calls from inside a handler
// are dropped.
using LogHandler = void (*)(LogLevel level, const char* file, int line,
                            std::string_view message) noexcept;

void SetLogLevel(LogLevel level) noexcept;
[[nodiscard]] LogLevel GetLogLevel() noexcept;
void SetLogHandler(LogHandler handler) noexcept;  // nullptr restores default stderr writer

namespace detail {

extern std::atomic<LogLevel> g_log_level;

[[gnu::cold, gnu::noinline]] void VLog(LogLevel level, const char* file, int line,
                                       std::string_view fmt, std::format_args args) noexcept;

[[noreturn, gnu::cold, gnu::noinline]] void VFatal(const char* file, int line, std::string_view fmt,
                                                   std::format_args args) noexcept;

template <class... Args>
void LogFmt(LogLevel level, const char* file, int line, std::format_string<Args...> fmt,
            Args&&... args) noexcept {
    VLog(level, file, line, fmt.get(), std::make_format_args(args...));
}

template <class... Args>
[[noreturn]] void FatalFmt(const char* file, int line, std::format_string<Args...> fmt,
                           Args&&... args) noexcept {
    VFatal(file, line, fmt.get(), std::make_format_args(args...));
}

}  // namespace detail
}  // namespace tinyio

#define TINYIO_LOG(level, fmt, ...)                                                       \
    do {                                                                                  \
        static_assert(::tinyio::LogLevel::level != ::tinyio::LogLevel::fatal,             \
                      "use TINYIO_FATAL(...) for fatal errors");                          \
        static_assert(::tinyio::LogLevel::level != ::tinyio::LogLevel::off,               \
                      "LogLevel::off is not a log severity");                             \
        if (::tinyio::LogLevel::level >=                                                  \
            ::tinyio::detail::g_log_level.load(std::memory_order_relaxed)) [[unlikely]] { \
            ::tinyio::detail::LogFmt(::tinyio::LogLevel::level,                           \
                                     ::tinyio::detail::BaseName(__FILE__), __LINE__,      \
                                     fmt __VA_OPT__(, ) __VA_ARGS__);                     \
        }                                                                                 \
    } while (false)

#define TINYIO_FATAL(fmt, ...)                                                 \
    ::tinyio::detail::FatalFmt(::tinyio::detail::BaseName(__FILE__), __LINE__, \
                               fmt __VA_OPT__(, ) __VA_ARGS__)
