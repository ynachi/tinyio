#include "tinyio/result.hpp"

#include <memory>
#include <system_error>
#include <utility>

#include <gtest/gtest.h>

using namespace tinyio;

namespace {

Result<int> MakeInt(int v, bool fail = false) noexcept {
    if (fail) {
        return Err(std::errc::invalid_argument);
    }
    return v;
}

Result<void> CheckVoid(bool fail = false) noexcept {
    if (fail) {
        return Err(std::errc::permission_denied);
    }
    return {};
}

Result<std::unique_ptr<int>> MakePtr(int v, bool fail = false) {
    if (fail) {
        return Err(std::errc::not_enough_memory);
    }
    return std::make_unique<int>(v);
}

Result<int> AddOne(int v) noexcept { return v + 1; }

}  // namespace

TEST(ResultTest, TryUnwrapsValueAndReturnsEarlyOnError) {
    auto fn = [](bool fail, bool& reached_after) -> Result<int> {
        const int a = TINYIO_TRY(MakeInt(40, fail));
        reached_after = true;
        return a + 2;
    };

    bool reached = false;
    auto ok = fn(false, reached);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 42);
    EXPECT_TRUE(reached);

    reached = false;
    auto err = fn(true, reached);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), std::errc::invalid_argument);
    EXPECT_FALSE(reached);
}

TEST(ResultTest, TrySupportsMoveOnlyPrvalueAndLvalue) {
    auto fn = [](bool fail) -> Result<int> {
        auto p1 = TINYIO_TRY(MakePtr(10, fail));
        auto res = MakePtr(32);
        auto p2 = TINYIO_TRY(std::move(res));
        return *p1 + *p2;
    };

    auto ok = fn(false);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 42);

    auto err = fn(true);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), std::errc::not_enough_memory);
}

TEST(ResultTest, TryCopiesFromConstLvalueWithoutMutating) {
    const Result<int> src = 7;
    auto fn = [&]() -> Result<int> {
        const int v = TINYIO_TRY(src);
        return v * 6;
    };

    auto ok = fn();
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 42);
    ASSERT_TRUE(src.has_value());
    EXPECT_EQ(*src, 7);
}

TEST(ResultTest, TryWorksWithVoidResults) {
    auto fn = [](bool fail, bool& reached_after) -> Result<void> {
        TINYIO_TRY(CheckVoid(fail));
        reached_after = true;
        return {};
    };

    bool reached = false;
    auto ok = fn(false, reached);
    ASSERT_TRUE(ok.has_value());
    EXPECT_TRUE(reached);

    reached = false;
    auto err = fn(true, reached);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), std::errc::permission_denied);
    EXPECT_FALSE(reached);
}

TEST(ResultTest, TrySupportsNestedExpressions) {
    auto fn = [](bool fail) -> Result<int> {
        return TINYIO_TRY(AddOne(TINYIO_TRY(MakeInt(41, fail))));
    };

    auto ok = fn(false);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 42);

    auto err = fn(true);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), std::errc::invalid_argument);
}
