/// \file logging.hpp
/// \brief Zero-dependency logging and fatal abort utilities for tinyio.
#pragma once

#include <atomic>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace tinyio {

enum class LogLevel : std::uint8_t {
    debug = 0,
    info = 1,
    warn = 2,
    error = 3,
    fatal = 4,
    off = 5,
};

using LogHandler = void (*)(LogLevel level, const char* file, int line,
                            std::string_view message) noexcept;

/// Sets the global minimum severity emitted by TINYIO_LOG (default: LogLevel::warn).
void SetLogLevel(LogLevel level) noexcept;

/// Returns the current global minimum log severity.
[[nodiscard]] LogLevel GetLogLevel() noexcept;

/// Installs a custom log handler. Passing nullptr restores the default stderr handler.
void SetLogHandler(LogHandler handler) noexcept;

namespace detail {

extern std::atomic<LogLevel> g_log_level;

void EmitLog(LogLevel level, const char* file, int line, std::string_view message) noexcept;

[[noreturn]] void Fatal(const char* file, int line, std::string_view message) noexcept;

template <typename... Args>
void LogFmt(const LogLevel level, const char* file, const int line, std::format_string<Args...> fmt,
            Args&&... args) noexcept {
    try {
        const std::string msg = std::format(fmt, std::forward<Args>(args)...);
        EmitLog(level, file, line, msg);
    } catch (...) {
        EmitLog(level, file, line, "<log formatting failed>");
    }
}

template <typename... Args>
[[noreturn]] void FatalFmt(const char* file, const int line, std::format_string<Args...> fmt,
                           Args&&... args) noexcept {
    std::string msg;
    try {
        msg = std::format(fmt, std::forward<Args>(args)...);
    } catch (...) {
        msg = "<fatal log formatting failed>";
    }
    Fatal(file, line, msg);
}

}  // namespace detail
}  // namespace tinyio

#define TINYIO_LOG(level, fmt, ...)                                                 \
    do {                                                                            \
        static_assert(::tinyio::LogLevel::level != ::tinyio::LogLevel::fatal,       \
                      "use TINYIO_FATAL(...) for fatal errors");                    \
        static_assert(::tinyio::LogLevel::level != ::tinyio::LogLevel::off,         \
                      "LogLevel::off is not a log severity");                       \
        if (::tinyio::LogLevel::level >=                                            \
            ::tinyio::detail::g_log_level.load(std::memory_order_relaxed)) {        \
            ::tinyio::detail::LogFmt(::tinyio::LogLevel::level, __FILE__, __LINE__, \
                                     fmt __VA_OPT__(, ) __VA_ARGS__);               \
        }                                                                           \
    } while (false)

#define TINYIO_FATAL(fmt, ...) \
    ::tinyio::detail::FatalFmt(__FILE__, __LINE__, fmt __VA_OPT__(, ) __VA_ARGS__)
