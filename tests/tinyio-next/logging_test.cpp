#include "tinyio-next/logging.hpp"

#include <string>
#include <string_view>

#include <gtest/gtest.h>

using namespace tinyio::next;

namespace {

struct Captured {
    LogLevel level = LogLevel::off;
    std::string file;
    int line = 0;
    std::string msg;
};

Captured g_last;

void CaptureHandler(LogLevel level, const char* file, int line, std::string_view msg) noexcept {
    g_last = {.level = level, .file = file, .line = line, .msg = std::string(msg)};
}

}  // namespace

TEST(LoggingTest, LevelFilterSkipsArgsAndHandlerReceivesBasename) {
    struct ResetGuard {
        ~ResetGuard() {
            SetLogHandler(nullptr);
            SetLogLevel(LogLevel::warn);
        }
    } guard;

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

TEST(LoggingDeathTest, FatalAbortsWithFormattedMessage) {
    EXPECT_DEATH(TINYIO_FATAL("boom {}", 42), "\\[FATAL\\] logging_test\\.cpp:[0-9]+: boom 42");
}
