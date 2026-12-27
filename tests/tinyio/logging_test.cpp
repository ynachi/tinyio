#include "tinyio/logging.hpp"

#include <cerrno>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyio/check.hpp"

using namespace tinyio;

namespace {

struct Captured {
    LogLevel level = LogLevel::off;
    std::string file;
    int line = 0;
    std::string msg;
    int calls = 0;
};

Captured g_last;

struct ResetGuard {
    ~ResetGuard() {
        SetLogHandler(nullptr);
        SetLogLevel(LogLevel::warn);
        g_last = {};
    }
};

void CaptureHandler(LogLevel level, const char* file, int line, std::string_view msg) noexcept {
    ++g_last.calls;
    g_last.level = level;
    g_last.file = file;
    g_last.line = line;
    g_last.msg = std::string(msg);
}

void ClobberErrnoHandler(LogLevel /*level*/, const char* /*file*/, int /*line*/,
                         std::string_view /*msg*/) noexcept {
    errno = EPIPE;
}

void RecursiveHandler(LogLevel level, const char* file, int line, std::string_view msg) noexcept {
    CaptureHandler(level, file, line, msg);
    TINYIO_LOG(error, "nested log must be dropped");
}

void RecursiveFatalHandler(LogLevel /*level*/, const char* /*file*/, int /*line*/,
                           std::string_view /*msg*/) noexcept {
    TINYIO_LOG(error, "nested log must be dropped");
    TINYIO_CHECK(false) << "nested check inside fatal handler";
}

}  // namespace

TEST(LoggingTest, LevelFilterSkipsArgsAndHandlerReceivesBasename) {
    ResetGuard guard;

    SetLogHandler(CaptureHandler);
    SetLogLevel(LogLevel::warn);

    int evals = 0;
    TINYIO_LOG(info, "ignored {}", ++evals);
    EXPECT_EQ(evals, 0);

    TINYIO_LOG(error, "code={}", ++evals);
    EXPECT_EQ(evals, 1);
    EXPECT_EQ(g_last.level, LogLevel::error);
    EXPECT_EQ(g_last.file, "logging_test.cpp");
    EXPECT_EQ(g_last.msg, "code=1");
}

TEST(LoggingTest, PreservesErrnoAcrossStderrAndCustomHandler) {
    ResetGuard guard;

    SetLogHandler(nullptr);
    SetLogLevel(LogLevel::error);
    errno = ENOENT;
    TINYIO_LOG(error, "stderr write must not clobber errno");
    EXPECT_EQ(errno, ENOENT);

    SetLogHandler(ClobberErrnoHandler);
    errno = EAGAIN;
    TINYIO_LOG(error, "custom handler must not clobber errno");
    EXPECT_EQ(errno, EAGAIN);
}

TEST(LoggingTest, RecursiveLogInsideHandlerIsDropped) {
    ResetGuard guard;

    SetLogHandler(RecursiveHandler);
    SetLogLevel(LogLevel::error);
    TINYIO_LOG(error, "outer");
    EXPECT_EQ(g_last.calls, 1);
    EXPECT_EQ(g_last.msg, "outer");
}

TEST(LoggingDeathTest, FatalAbortsWithFormattedMessage) {
    EXPECT_DEATH(TINYIO_FATAL("boom {}", 42), "\\[FATAL\\] logging_test\\.cpp:[0-9]+: boom 42");
}

TEST(LoggingDeathTest, FatalWritesStderrFirstAndBreaksHandlerRecursion) {
    EXPECT_DEATH(
        {
            SetLogHandler(RecursiveFatalHandler);
            TINYIO_FATAL("outer {}", 7);
        },
        "\\[FATAL\\] logging_test\\.cpp:[0-9]+: outer 7");
}
