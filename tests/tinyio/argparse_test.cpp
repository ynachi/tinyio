#include "argparse.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace {

class MemStream {
public:
    MemStream() : file_(::open_memstream(&buf_, &size_)) {
        if (file_ == nullptr) {
            std::abort();
        }
    }

    ~MemStream() {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
        std::free(buf_);
    }

    MemStream(const MemStream&) = delete;
    MemStream& operator=(const MemStream&) = delete;

    [[nodiscard]] std::FILE* File() const noexcept { return file_; }

    [[nodiscard]] std::string Read() {
        std::fflush(file_);
        return std::string(buf_, size_);
    }

private:
    char* buf_ = nullptr;
    std::size_t size_ = 0;
    std::FILE* file_ = nullptr;
};

struct UnsupportedType {
    int x = 0;
};

template <class T>
concept DefaultOptionSupported =
    requires(argparse::ArgParser& p, T& target) { p.Option("opt", target, "help"); };

static_assert(DefaultOptionSupported<int>);
static_assert(DefaultOptionSupported<std::uint16_t>);
static_assert(DefaultOptionSupported<double>);
static_assert(DefaultOptionSupported<float>);
static_assert(DefaultOptionSupported<std::string>);
static_assert(DefaultOptionSupported<std::filesystem::path>);
static_assert(!DefaultOptionSupported<bool>);
static_assert(!DefaultOptionSupported<char>);
static_assert(!DefaultOptionSupported<UnsupportedType>);

}  // namespace

TEST(ArgParserTest, ParsesTypedOptionsBothSyntaxes) {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080;
    std::int32_t offset = 0;
    float ratio = 1.0F;
    double threshold = 0.5;
    std::filesystem::path file = "default.dat";

    argparse::ArgParser args("Test tool.");
    args.Option("host", host, "bind host")
        .Option("port", port, "listen port")
        .Option("offset", offset, "signed offset")
        .Option("ratio", ratio, "sample ratio")
        .Option("threshold", threshold, "threshold")
        .Option("file", file, "path");

    const std::array argv = {
        "tool",         "--host=0.0.0.0", "--port", "9090",   "--offset",   "-42",
        "--ratio=0.25", "--threshold",    "1.5e-2", "--file", "/tmp/x.dat",
    };
    MemStream out;
    MemStream err;
    const auto rc = args.Parse(static_cast<int>(argv.size()), argv.data(), out.File(), err.File());
    EXPECT_FALSE(rc.has_value());
    EXPECT_EQ(out.Read(), "");
    EXPECT_EQ(err.Read(), "");

    EXPECT_EQ(host, "0.0.0.0");
    EXPECT_EQ(port, 9090U);
    EXPECT_EQ(offset, -42);
    EXPECT_FLOAT_EQ(ratio, 0.25F);
    EXPECT_DOUBLE_EQ(threshold, 0.015);
    EXPECT_EQ(file, "/tmp/x.dat");
}

TEST(ArgParserTest, ParsesAndValidatesHexIntegersAndFloatingPoint) {
    std::uint32_t flags = 0;
    std::int32_t signed_val = 0;
    double d = 1.0;

    argparse::ArgParser args;
    args.Option("flags", flags, "bitmask")
        .Option("signed", signed_val, "signed int")
        .Option("d", d, "double");

    const std::array ok_argv = {"tool", "--flags=0x1000", "--signed", "0X7f", "--d", "-3.25"};
    MemStream out;
    MemStream err;
    EXPECT_FALSE(
        args.Parse(static_cast<int>(ok_argv.size()), ok_argv.data(), out.File(), err.File())
            .has_value());
    EXPECT_EQ(flags, 0x1000U);
    EXPECT_EQ(signed_val, 0x7F);
    EXPECT_DOUBLE_EQ(d, -3.25);

    for (const char* bad : {"", "0x", "0X", "0x-1", "0x+1", "0x100000000", "12z"}) {
        const std::array bad_argv = {"tool", "--flags", bad};
        MemStream bad_err;
        EXPECT_EQ(args.Parse(static_cast<int>(bad_argv.size()), bad_argv.data(), out.File(),
                             bad_err.File()),
                  2)
            << "for input: " << bad;
        EXPECT_NE(bad_err.Read().find("invalid value"), std::string::npos);
    }

    for (const char* bad_double : {"", "nan", "NaN", "inf", "-inf", "1.0xyz"}) {
        const std::array bad_argv = {"tool", "--d", bad_double};
        MemStream bad_err;
        EXPECT_EQ(args.Parse(static_cast<int>(bad_argv.size()), bad_argv.data(), out.File(),
                             bad_err.File()),
                  2)
            << "for double: " << bad_double;
    }
}

TEST(ArgParserTest, ParseByteSizeSupportsSuffixesHexAndRejectsOverflow) {
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("512"), 512ULL);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("64k"), 64ULL << 10U);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("64K"), 64ULL << 10U);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("16m"), 16ULL << 20U);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("16M"), 16ULL << 20U);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("2g"), 2ULL << 30U);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("2G"), 2ULL << 30U);
    EXPECT_EQ(argparse::ParseByteSize<std::uint64_t>("0x1000"), 0x1000ULL);

    EXPECT_FALSE(argparse::ParseByteSize<std::uint64_t>("").has_value());
    EXPECT_FALSE(argparse::ParseByteSize<std::uint64_t>("M").has_value());
    EXPECT_FALSE(argparse::ParseByteSize<std::uint64_t>("0x10k").has_value());
    EXPECT_FALSE(argparse::ParseByteSize<std::uint64_t>("-1").has_value());
    EXPECT_FALSE(argparse::ParseByteSize<std::uint16_t>("1M").has_value());
    EXPECT_FALSE(argparse::ParseByteSize<std::uint8_t>("1K").has_value());
    EXPECT_FALSE(argparse::ParseByteSize<std::uint32_t>("4G").has_value());
}

TEST(ArgParserTest, FlagSetsTrueAndRejectsValue) {
    bool verbose = false;
    argparse::ArgParser args;
    args.Flag("verbose", verbose, "verbose output");

    const std::array bad = {"tool", "--verbose=true"};
    MemStream out;
    MemStream err;
    EXPECT_EQ(args.Parse(static_cast<int>(bad.size()), bad.data(), out.File(), err.File()), 2);
    EXPECT_FALSE(verbose);
    EXPECT_NE(err.Read().find("takes no value"), std::string::npos);

    const std::array ok = {"tool", "--verbose"};
    EXPECT_FALSE(
        args.Parse(static_cast<int>(ok.size()), ok.data(), out.File(), err.File()).has_value());
    EXPECT_TRUE(verbose);
}

TEST(ArgParserTest, HandlesPositionalsAndDoubleDash) {
    std::uint16_t port = 80;
    std::vector<std::string> items;
    argparse::ArgParser args;
    args.Option("port", port, "port").Positionals(items, "ITEM", "items to process");

    const std::array argv = {"tool", "first", "-", "--port=443", "--", "--help", "--port", "last"};
    MemStream out;
    MemStream err;
    EXPECT_FALSE(
        args.Parse(static_cast<int>(argv.size()), argv.data(), out.File(), err.File()).has_value());
    EXPECT_EQ(out.Read(), "");
    EXPECT_EQ(err.Read(), "");
    EXPECT_EQ(port, 443U);
    ASSERT_EQ(items.size(), 5U);
    EXPECT_EQ(items[0], "first");
    EXPECT_EQ(items[1], "-");
    EXPECT_EQ(items[2], "--help");
    EXPECT_EQ(items[3], "--port");
    EXPECT_EQ(items[4], "last");

    argparse::ArgParser no_pos;
    const std::array unexpected = {"tool", "extra"};
    MemStream err2;
    EXPECT_EQ(no_pos.Parse(static_cast<int>(unexpected.size()), unexpected.data(), out.File(),
                           err2.File()),
              2);
    EXPECT_NE(err2.Read().find("unexpected argument 'extra'"), std::string::npos);
}

TEST(ArgParserTest, HelpFormattingAndHelpWithValueError) {
    std::uint16_t port = 8080;
    std::string empty_help_opt = "abc";
    bool dry_run = false;
    std::vector<std::string> hosts;

    argparse::ArgParser args("Probe hosts.");
    args.Option("port", port, "TCP port")
        .Option("tag", empty_help_opt, "")
        .Flag("dry-run", dry_run, "do not connect")
        .Positionals(hosts, "HOST", "target hosts");

    const std::array help_argv = {"/usr/bin/probe", "--help"};
    MemStream out;
    MemStream err;
    EXPECT_EQ(
        args.Parse(static_cast<int>(help_argv.size()), help_argv.data(), out.File(), err.File()),
        0);
    EXPECT_EQ(err.Read(), "");

    const std::string help_text = out.Read();
    EXPECT_NE(help_text.find("Usage: /usr/bin/probe [options] HOST...\n"), std::string::npos);
    EXPECT_NE(help_text.find("\nProbe hosts.\n"), std::string::npos);
    const auto args_pos = help_text.find("\nArguments:\n");
    const auto opts_pos = help_text.find("\nOptions:\n");
    ASSERT_NE(args_pos, std::string::npos);
    ASSERT_NE(opts_pos, std::string::npos);
    EXPECT_LT(args_pos, opts_pos);
    EXPECT_NE(help_text.find("  --port=PORT  TCP port (default: 8080)\n"), std::string::npos);
    EXPECT_NE(help_text.find("  --tag=TAG    (default: abc)\n"), std::string::npos);
    EXPECT_NE(help_text.find("  --dry-run    do not connect\n"), std::string::npos);

    const std::array bad_help = {"/usr/bin/probe", "--help=1"};
    MemStream out2;
    MemStream err2;
    EXPECT_EQ(
        args.Parse(static_cast<int>(bad_help.size()), bad_help.data(), out2.File(), err2.File()),
        2);
    EXPECT_EQ(out2.Read(), "");
    EXPECT_NE(err2.Read().find("option '--help' takes no value"), std::string::npos);
}

TEST(ArgParserTest, ParseIsTransactionalAndHandlesNullArgv) {
    int count = 5;
    std::vector<std::string> pos = {"initial"};
    argparse::ArgParser args;
    args.Option("count", count, "item count").Positionals(pos, "ITEM", "items");

    const std::array fail_argv = {"tool", "--count", "99", "newpos", "--unknown"};
    MemStream out;
    MemStream err;
    EXPECT_EQ(
        args.Parse(static_cast<int>(fail_argv.size()), fail_argv.data(), out.File(), err.File()),
        2);
    EXPECT_EQ(count, 5);
    ASSERT_EQ(pos.size(), 1U);
    EXPECT_EQ(pos[0], "initial");

    const std::array help_argv = {"tool", "--count=12", "other", "--help"};
    EXPECT_EQ(
        args.Parse(static_cast<int>(help_argv.size()), help_argv.data(), out.File(), err.File()),
        0);
    EXPECT_EQ(count, 5);
    ASSERT_EQ(pos.size(), 1U);
    EXPECT_EQ(pos[0], "initial");

    // Repeated Parse resets prog_ and replaces positionals_; last option wins.
    const std::array ok_argv = {"second", "--count", "7", "--count=9", "p1"};
    EXPECT_FALSE(
        args.Parse(static_cast<int>(ok_argv.size()), ok_argv.data(), out.File(), err.File())
            .has_value());
    EXPECT_EQ(count, 9);
    ASSERT_EQ(pos.size(), 1U);
    EXPECT_EQ(pos[0], "p1");

    const std::array null_elem = {"tool", static_cast<const char*>(nullptr)};
    MemStream err2;
    EXPECT_EQ(args.Parse(2, null_elem.data(), out.File(), err2.File()), 2);
    EXPECT_EQ(args.Parse(2, nullptr, out.File(), err2.File()), 2);

    MemStream out0;
    EXPECT_FALSE(args.Parse(0, nullptr, out0.File(), err2.File()).has_value());
}

TEST(ArgParserTest, ReportsMissingValueAndUnknownShortOption) {
    int n = 0;
    argparse::ArgParser args;
    args.Option("n", n, "number");

    MemStream out;
    MemStream err;
    const std::array missing = {"tool", "--n"};
    EXPECT_EQ(args.Parse(static_cast<int>(missing.size()), missing.data(), out.File(), err.File()),
              2);
    EXPECT_NE(err.Read().find("option '--n' needs a value"), std::string::npos);

    MemStream err2;
    const std::array short_opt = {"tool", "-h"};
    EXPECT_EQ(
        args.Parse(static_cast<int>(short_opt.size()), short_opt.data(), out.File(), err2.File()),
        2);
    EXPECT_NE(err2.Read().find("unknown option '-h'"), std::string::npos);
}

TEST(ArgParserTest, ValidatesOptionNamesAtRegistration) {
    int x = 0;
    bool f = false;
    argparse::ArgParser args;
    args.Option("valid", x, "valid");

    EXPECT_THROW((void)args.Option("", x, "empty"), std::invalid_argument);
    EXPECT_THROW((void)args.Option("help", x, "reserved"), std::invalid_argument);
    EXPECT_THROW((void)args.Option("-bad", x, "leading dash"), std::invalid_argument);
    EXPECT_THROW((void)args.Option("a=b", x, "equals"), std::invalid_argument);
    EXPECT_THROW((void)args.Option("a b", x, "space"), std::invalid_argument);
    EXPECT_THROW((void)args.Option("valid", x, "duplicate"), std::invalid_argument);
    EXPECT_THROW((void)args.Flag("valid", f, "duplicate flag"), std::invalid_argument);
    EXPECT_THROW((void)args.Flag("help", f, "reserved flag"), std::invalid_argument);
}

TEST(ArgParserTest, SupportsMoveOnlyCustomConverters) {
    auto token = std::make_unique<int>(3);
    int out_val = 0;
    argparse::ArgParser args;
    args.Option("scaled", out_val, "scaled int",
                [mult = std::move(token)](std::string_view sv) -> std::optional<int> {
                    const auto parsed = argparse::Traits<int>::Parse(sv);
                    if (!parsed) {
                        return std::nullopt;
                    }
                    return *parsed * *mult;
                });

    const std::array argv = {"tool", "--scaled=7"};
    MemStream out;
    MemStream err;
    EXPECT_FALSE(
        args.Parse(static_cast<int>(argv.size()), argv.data(), out.File(), err.File()).has_value());
    EXPECT_EQ(out_val, 21);
}
