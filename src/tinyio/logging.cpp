#include "tinyio/logging.hpp"

#include <execinfo.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <new>
#include <string>

#include "tinyio/check.hpp"

#if TINYIO_HAVE_STD_STACKTRACE
#    include <stacktrace>
#endif

namespace tinyio {

namespace {

std::atomic<LogHandler> g_log_handler{nullptr};
thread_local bool g_in_handler = false;
thread_local bool g_in_fatal = false;

struct ErrnoGuard {
    int saved = errno;
    ErrnoGuard() noexcept = default;
    ~ErrnoGuard() noexcept { errno = saved; }
    ErrnoGuard(const ErrnoGuard&) = delete;
    ErrnoGuard& operator=(const ErrnoGuard&) = delete;
};

struct HandlerGuard {
    HandlerGuard() noexcept { g_in_handler = true; }
    ~HandlerGuard() noexcept { g_in_handler = false; }
    HandlerGuard(const HandlerGuard&) = delete;
    HandlerGuard& operator=(const HandlerGuard&) = delete;
};

// Bounded buffer + proxy output iterator for std::vformat_to (0 heap allocations).
struct BoundedBuf {
    char* data = nullptr;
    std::size_t cap = 0;
    std::size_t len = 0;

    void Push(char c) noexcept {
        if (len < cap) {
            data[len++] = c;
        }
    }

    [[nodiscard]] std::string_view View() const noexcept { return {data, len}; }
};

struct BoundedOutIt {
    using difference_type = std::ptrdiff_t;
    BoundedBuf* buf = nullptr;

    BoundedOutIt& operator=(char c) noexcept {
        buf->Push(c);
        return *this;
    }
    BoundedOutIt& operator*() noexcept { return *this; }
    BoundedOutIt& operator++() noexcept { return *this; }
    BoundedOutIt operator++(int) noexcept { return *this; }
};

static_assert(std::output_iterator<BoundedOutIt, const char&>);

[[nodiscard]] const char* LevelName(LogLevel level) noexcept {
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

[[nodiscard]] const char* RuntimeBaseName(const char* path) noexcept {
    if (path == nullptr) {
        return "";
    }
    const char* slash = std::strrchr(path, '/');
    return slash != nullptr ? slash + 1 : path;
}

void WriteStderr(const char* data, std::size_t len) noexcept {
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(STDERR_FILENO, data + off, len - off);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

void WriteStderrLine(LogLevel level, const char* file, int line,
                     std::string_view message) noexcept {
    // Single write <= PIPE_BUF (4096 B) is atomic across threads without a mutex.
    std::array<char, 1152> storage;
    BoundedBuf out{.data = storage.data(), .cap = storage.size() - 1};
    try {
        std::format_to(BoundedOutIt{&out}, "[{}] {}:{}: {}", LevelName(level),
                       RuntimeBaseName(file), line, message);
    } catch (...) {
        return;
    }
    storage[out.len++] = '\n';
    WriteStderr(storage.data(), out.len);
}

std::string_view FormatPayload(std::array<char, 1024>& storage, std::string_view fmt,
                               std::format_args args) noexcept {
    BoundedBuf out{.data = storage.data(), .cap = storage.size()};
    try {
        std::vformat_to(BoundedOutIt{&out}, fmt, args);
        return out.View();
    } catch (...) {
        return "<log formatting failed>";
    }
}

void PrintStacktraceToStderr() noexcept {
#if TINYIO_HAVE_STD_STACKTRACE
    try {
        const std::string trace = std::to_string(std::stacktrace::current());
        if (!trace.empty()) {
            WriteStderr(trace.data(), trace.size());
            if (trace.back() != '\n') {
                WriteStderr("\n", 1);
            }
            return;
        }
    } catch (...) {
    }
#endif
    std::array<void*, 64> frames{};
    const int count = ::backtrace(frames.data(), static_cast<int>(frames.size()));
    if (count > 0) {
        ::backtrace_symbols_fd(frames.data(), count, STDERR_FILENO);
    }
}

[[noreturn, gnu::cold, gnu::noinline]] void Fatal(const char* file, int line,
                                                  std::string_view message) noexcept {
    WriteStderrLine(LogLevel::fatal, file, line, message);
    if (g_in_fatal) {
        std::abort();
    }
    g_in_fatal = true;
    PrintStacktraceToStderr();
    if (const LogHandler handler = g_log_handler.load(std::memory_order_acquire);
        handler != nullptr && !g_in_handler) {
        const HandlerGuard guard;
        handler(LogLevel::fatal, file, line, message);
    }
    std::abort();
}

}  // namespace

void SetLogLevel(LogLevel level) noexcept {
    detail::g_log_level.store(level, std::memory_order_relaxed);
}

LogLevel GetLogLevel() noexcept { return detail::g_log_level.load(std::memory_order_relaxed); }

void SetLogHandler(LogHandler handler) noexcept {
    g_log_handler.store(handler, std::memory_order_release);
}

namespace detail {

std::atomic<LogLevel> g_log_level{LogLevel::warn};

void VLog(LogLevel level, const char* file, int line, std::string_view fmt,
          std::format_args args) noexcept {
    if (g_in_handler) {
        return;
    }
    const ErrnoGuard errno_guard;
    std::array<char, 1024> storage;
    const std::string_view msg = FormatPayload(storage, fmt, args);
    if (const LogHandler handler = g_log_handler.load(std::memory_order_acquire);
        handler != nullptr) {
        const HandlerGuard handler_guard;
        handler(level, file, line, msg);
        return;
    }
    WriteStderrLine(level, file, line, msg);
}

void VFatal(const char* file, int line, std::string_view fmt, std::format_args args) noexcept {
    std::array<char, 1024> storage;
    Fatal(file, line, FormatPayload(storage, fmt, args));
}

CheckFailure::CheckFailure(const char* file, int line, const char* expr) noexcept
    : file_(file), line_(line) {
    try {
        stream_ << "Check failed: " << expr << ' ';
    } catch (...) {
    }
}

CheckFailure& CheckFailure::Create(const char* file, int line, const char* expr) noexcept {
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
