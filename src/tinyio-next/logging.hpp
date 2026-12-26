#pragma once
// Zero-dependency std::format logger and fatal abort for tinyio-next.
// Formatting is type-erased to VLog/VFatal in logging.cpp and written into a
// stack buffer so call sites stay small and logging allocates zero heap memory.

#include <atomic>
#include <cstdint>
#include <format>
#include <string_view>

#include "tinyio-next/check.hpp"

namespace tinyio::next {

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
}  // namespace tinyio::next

#define TINYIO_LOG(level, fmt, ...)                                                              \
    do {                                                                                         \
        static_assert(::tinyio::next::LogLevel::level != ::tinyio::next::LogLevel::fatal,        \
                      "use TINYIO_FATAL(...) for fatal errors");                                 \
        static_assert(::tinyio::next::LogLevel::level != ::tinyio::next::LogLevel::off,          \
                      "LogLevel::off is not a log severity");                                    \
        if (::tinyio::next::LogLevel::level >=                                                   \
            ::tinyio::next::detail::g_log_level.load(std::memory_order_relaxed)) [[unlikely]] {  \
            ::tinyio::next::detail::LogFmt(::tinyio::next::LogLevel::level,                      \
                                           ::tinyio::next::detail::BaseName(__FILE__), __LINE__, \
                                           fmt __VA_OPT__(, ) __VA_ARGS__);                      \
        }                                                                                        \
    } while (false)

#define TINYIO_FATAL(fmt, ...)                                                             \
    ::tinyio::next::detail::FatalFmt(::tinyio::next::detail::BaseName(__FILE__), __LINE__, \
                                     fmt __VA_OPT__(, ) __VA_ARGS__)
