#include "tinyio/tinyio.hpp"
#include "tinyio/version.h"

#ifdef CHECK
#    error "tinyio public headers must not define unprefixed CHECK"
#endif

#include <csignal>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace {

struct LogRecord {
    tinyio::LogLevel level;
    std::string file;
    int line;
    std::string message;
};

std::vector<LogRecord> g_records;

void CaptureHandler(const tinyio::LogLevel level, const char* file, const int line,
                    const std::string_view message) noexcept {
    g_records.push_back(LogRecord{
        .level = level,
        .file = file != nullptr ? file : "",
        .line = line,
        .message = std::string(message),
    });
}

class LoggingTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_records.clear();
        prev_level_ = tinyio::GetLogLevel();
    }

    void TearDown() override {
        tinyio::SetLogHandler(nullptr);
        tinyio::SetLogLevel(prev_level_);
        g_records.clear();
    }

    tinyio::LogLevel prev_level_ = tinyio::LogLevel::warn;
};

}  // namespace

TEST_F(LoggingTest, DefaultLevelIsWarnAndVersionStringIsPopulated) {
    EXPECT_EQ(tinyio::GetLogLevel(), tinyio::LogLevel::warn);
    const std::string expected_version =
        std::format("{}.{}.{}", TINYIO_VERSION_MAJOR, TINYIO_VERSION_MINOR, TINYIO_VERSION_PATCH);
    EXPECT_EQ(TINYIO_VERSION_STRING, expected_version);
}

TEST_F(LoggingTest, CustomHandlerCapturesAndFiltersRecords) {
    tinyio::SetLogHandler(CaptureHandler);
    tinyio::SetLogLevel(tinyio::LogLevel::warn);

    int side_effect = 0;
    auto bump = [&]() {
        ++side_effect;
        return side_effect;
    };

    TINYIO_LOG(debug, "filtered {}", bump());
    TINYIO_LOG(info, "filtered {}", bump());
    EXPECT_EQ(side_effect, 0);
    EXPECT_TRUE(g_records.empty());

    TINYIO_LOG(warn, "warning {}", 7);
    TINYIO_LOG(error, "error {}", "boom");
    ASSERT_EQ(g_records.size(), 2u);
    EXPECT_EQ(g_records[0].level, tinyio::LogLevel::warn);
    EXPECT_GT(g_records[0].line, 0);
    EXPECT_EQ(g_records[0].message, "warning 7");
    EXPECT_EQ(g_records[1].level, tinyio::LogLevel::error);
    EXPECT_EQ(g_records[1].message, "error boom");
}

TEST(LoggingDeathTest, TinyioCheckAbortsWithMessage) {
    EXPECT_EXIT(
        {
            if (true) {
                TINYIO_CHECK(false) << "custom detail";
            } else {
            }
        },
        ::testing::KilledBySignal(SIGABRT),
        "\\[FATAL\\] logging_test\\.cc:[0-9]+: Check failed: false custom detail");
}

TEST(LoggingDeathTest, TinyioFatalAbortsWithFormattedMessage) {
    EXPECT_EXIT(
        {
            tinyio::SetLogLevel(tinyio::LogLevel::off);
            TINYIO_FATAL("fatal code {}", 42);
        },
        ::testing::KilledBySignal(SIGABRT), "\\[FATAL\\] logging_test\\.cc:[0-9]+: fatal code 42");
}

TEST(LoggingDeathTest, TinyioFatalInvokesCustomHandlerAndWritesStderr) {
    EXPECT_EXIT(
        {
            tinyio::SetLogHandler([](const tinyio::LogLevel level, const char* file, const int line,
                                     const std::string_view message) noexcept {
                std::fprintf(stderr, "CUSTOM_HANDLER_FATAL[%d] %s:%d %.*s\n",
                             static_cast<int>(level), file != nullptr ? file : "", line,
                             static_cast<int>(message.size()), message.data());
                std::fflush(stderr);
            });
            TINYIO_FATAL("disk full {}", 99);
        },
        ::testing::KilledBySignal(SIGABRT),
        "CUSTOM_HANDLER_FATAL\\[4\\] .*logging_test\\.cc:[0-9]+ disk full 99\n"
        "\\[FATAL\\] logging_test\\.cc:[0-9]+: disk full 99");
}
