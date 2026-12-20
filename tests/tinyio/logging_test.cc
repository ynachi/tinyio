#include "tinyio/tinyio.hpp"
#include "tinyio/version.h"

#ifdef CHECK
#    error "tinyio public headers must not define unprefixed CHECK"
#endif

#include <csignal>
#include <cstdio>
#include <cstring>
#include <format>
#include <memory>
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

TEST_F(LoggingTest, DefaultHandlerFormatsNonNullTerminatedStringViewSafely) {
    // Heap allocation with exact size (no trailing NUL byte): under ASan,
    // reading past raw[3] via strlen() immediately triggers heap-buffer-overflow.
    auto raw = std::make_unique<char[]>(4);  // NOLINT(modernize-avoid-c-arrays)
    std::memcpy(raw.get(), "SAFE", 4);

    constexpr std::string_view k_full = "prefix_SLICE_suffix";
    const std::string_view mid = k_full.substr(7, 5);

    testing::internal::CaptureStderr();
    tinyio::detail::EmitLog(tinyio::LogLevel::error, "/path/to/logging_test.cc", 77,
                            std::string_view(raw.get(), 4));
    tinyio::detail::EmitLog(tinyio::LogLevel::warn, "logging_test.cc", 88, mid);
    const std::string out = testing::internal::GetCapturedStderr();

    EXPECT_EQ(out,
              "[ERROR] logging_test.cc:77: SAFE\n"
              "[WARN] logging_test.cc:88: SLICE\n");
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

TEST(LoggingDeathTest, FatalFormatsNonNullTerminatedStringViewSafely) {
    EXPECT_EXIT(
        {
            auto raw = std::make_unique<char[]>(5);  // NOLINT(modernize-avoid-c-arrays)
            std::memcpy(raw.get(), "ABORT", 5);
            tinyio::detail::Fatal("/dir/logging_test.cc", 123, std::string_view(raw.get(), 5));
        },
        ::testing::KilledBySignal(SIGABRT), "\\[FATAL\\] logging_test\\.cc:123: ABORT");
}
