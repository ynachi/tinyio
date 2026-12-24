#include "tinyio/logging.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <print>

#include "tinyio/check.hpp"

#if TINYIO_HAVE_STD_STACKTRACE
#    include <stacktrace>
#else
#    include <execinfo.h>
#    include <unistd.h>
#endif

namespace tinyio {

namespace {

std::atomic<LogHandler> g_log_handler{nullptr};
std::mutex g_stderr_mutex;

[[nodiscard]] const char* LevelName(const LogLevel level) noexcept {
    switch (level) {
        case LogLevel::debug:
            return "DEBUG";
        case LogLevel::info:
            return "INFO";
        case LogLevel::warn:
            return "WARN";
        case LogLevel::error:
            return "ERROR";
        case LogLevel::fatal:
            return "FATAL";
        case LogLevel::off:
            return "OFF";
    }
    return "UNKNOWN";
}

[[nodiscard]] const char* BaseName(const char* path) noexcept {
    if (path == nullptr) {
        return "";
    }
    const char* slash = std::strrchr(path, '/');
    return slash != nullptr ? slash + 1 : path;
}

void DefaultLogHandler(const LogLevel level, const char* file, const int line,
                       const std::string_view message) noexcept {
    std::lock_guard<std::mutex> lock(g_stderr_mutex);
    try {
        std::println(stderr, "[{}] {}:{}: {}", LevelName(level), BaseName(file), line, message);
    } catch (...) {
    }
}

void PrintStacktraceToStderr() noexcept {
#if TINYIO_HAVE_STD_STACKTRACE
    try {
        const std::string trace = std::to_string(std::stacktrace::current());
        if (!trace.empty()) {
            std::fwrite(trace.data(), 1, trace.size(), stderr);
            if (trace.back() != '\n') {
                std::fputc('\n', stderr);
            }
        }
    } catch (...) {
    }
#else
    void* frames[64];
    const int count = ::backtrace(frames, 64);
    if (count > 0) {
        ::backtrace_symbols_fd(frames, count, STDERR_FILENO);
    }
#endif
}

}  // namespace

void SetLogLevel(const LogLevel level) noexcept {
    detail::g_log_level.store(level, std::memory_order_relaxed);
}

LogLevel GetLogLevel() noexcept { return detail::g_log_level.load(std::memory_order_relaxed); }

void SetLogHandler(const LogHandler handler) noexcept {
    g_log_handler.store(handler, std::memory_order_release);
}

namespace detail {

std::atomic<LogLevel> g_log_level{LogLevel::warn};

void EmitLog(const LogLevel level, const char* file, const int line,
             const std::string_view message) noexcept {
    const LogHandler handler = g_log_handler.load(std::memory_order_acquire);
    if (handler != nullptr) {
        handler(level, file, line, message);
        return;
    }
    DefaultLogHandler(level, file, line, message);
}

[[noreturn]] void Fatal(const char* file, const int line, const std::string_view message) noexcept {
    if (const LogHandler handler = g_log_handler.load(std::memory_order_acquire);
        handler != nullptr) {
        handler(LogLevel::fatal, file, line, message);
    }
    {
        std::lock_guard<std::mutex> lock(g_stderr_mutex);
        try {
            std::println(stderr, "[FATAL] {}:{}: {}", BaseName(file), line, message);
        } catch (...) {
        }
        std::fflush(stderr);
        PrintStacktraceToStderr();
        std::fflush(stderr);
    }
    std::abort();
}

CheckFailure::CheckFailure(const char* file, const int line, const char* expr) noexcept
    : file_(file), line_(line) {
    try {
        stream_ << "Check failed: " << expr << ' ';
    } catch (...) {
    }
}

CheckFailure& CheckFailure::Create(const char* file, const int line, const char* expr) noexcept {
    auto* failure = new (std::nothrow) CheckFailure(file, line, expr);
    if (failure == nullptr) {
        Fatal(file, line, expr != nullptr ? expr : "Check failed");
    }
    return *failure;
}

void CheckFailure::Abort() noexcept {
    std::string msg;
    try {
        msg = stream_.str();
    } catch (...) {
        msg = "Check failed";
    }
    const char* file = file_;
    const int line = line_;
    delete this;
    Fatal(file, line, msg);
}

}  // namespace detail
}  // namespace tinyio
