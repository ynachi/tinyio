// A small command-line parser shared by tinyio's examples and benchmarks.
//
// This header is NOT part of the installed tinyio library: it lives outside
// src/tinyio and is only reachable through the non-installed tinyio::support
// target. Keep it small. It covers what the bundled programs need, nothing
// more: long options, flags, positionals and a generated --help.
//
//   std::string ip = "0.0.0.0";
//   std::uint16_t port = 8080;
//   argparse::ArgParser args("Echo server.");
//   args.Option("ip", ip, "address to bind")
//       .Option("port", port, "port to listen on");
//   if (auto exit_code = args.Parse(argc, argv)) {
//       return *exit_code;  // --help (0) or a usage error (2)
//   }
//
// Accepted syntax:
//   --name=value  or  --name value   options (any type with a Traits<T>; integers
//                                    accept decimal and 0x/0X hex literals)
//   --name                            flags (bool, default-false switch)
//   anything else                     positionals, when Positionals() is set
//   --                                everything after it is positional
//
// No short options, no option bundling, no subcommands; returns an exit code
// instead of throwing on usage errors.
#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace argparse {

// ---------------------------------------------------------------------------
// Value conversion. Specialize Traits<T> to support another option type:
//   static std::optional<T> Parse(std::string_view text);  // nullopt = invalid
//   static std::string Format(const T& value);             // optional, for --help
// ---------------------------------------------------------------------------

template <class T>
struct Traits;

// Integers parsed as numbers. Character types are excluded on purpose: a
// `char` option would be ambiguous between "a digit" and "a character".
template <class T>
concept Integer = std::integral<T> && !std::same_as<T, bool> && !std::same_as<T, char> &&
                  !std::same_as<T, wchar_t> && !std::same_as<T, char8_t> &&
                  !std::same_as<T, char16_t> && !std::same_as<T, char32_t>;

namespace detail {
// Whole-string std::from_chars for decimal or 0x/0X hex integers: rejects
// empty text, trailing garbage and out-of-range values (so --port=70000 is
// an error instead of wrapping).
template <Integer T>
std::optional<T> ParseInteger(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    int base = 10;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text.remove_prefix(2);
        if (text.empty() || text.front() == '-' || text.front() == '+') {
            return std::nullopt;
        }
    }
    const char* first = text.data();
    const char* last = first + text.size();
    T value{};
    const auto [ptr, ec] = std::from_chars(first, last, value, base);
    if (ec != std::errc{} || ptr != last) {
        return std::nullopt;
    }
    return value;
}
}  // namespace detail

template <Integer T>
struct Traits<T> {
    static std::optional<T> Parse(std::string_view text) { return detail::ParseInteger<T>(text); }
    static std::string Format(const T& value) { return std::format("{}", value); }
};

template <class T>
    requires std::same_as<T, float> || std::same_as<T, double>
struct Traits<T> {
    static std::optional<T> Parse(std::string_view text) {
        if (text.empty()) {
            return std::nullopt;
        }
        const char* first = text.data();
        const char* last = first + text.size();
        T value{};
        const auto [ptr, ec] = std::from_chars(first, last, value);
        if (ec != std::errc{} || ptr != last || !std::isfinite(value)) {
            return std::nullopt;
        }
        return value;
    }
    static std::string Format(const T& value) { return std::format("{}", value); }
};

template <>
struct Traits<std::string> {
    static std::optional<std::string> Parse(std::string_view text) { return std::string(text); }
    static std::string Format(const std::string& value) { return value; }
};

template <>
struct Traits<std::filesystem::path> {
    static std::optional<std::filesystem::path> Parse(std::string_view text) {
        return std::filesystem::path(text);
    }
    static std::string Format(const std::filesystem::path& value) { return value.string(); }
};

// A byte count with an optional binary suffix: 512, 64k, 16M, 1G (k = 1024),
// or a bare hex count such as 0x1000. Pass it as the custom converter of
// Option(): args.Option("bytes", n, "...", argparse::ParseByteSize<std::uint64_t>).
template <std::unsigned_integral T>
    requires Integer<T>
std::optional<T> ParseByteSize(std::string_view text) {
    unsigned shift = 0;
    if (!text.empty()) {
        switch (text.back()) {
            case 'k':
            case 'K':
                shift = 10;
                break;
            case 'm':
            case 'M':
                shift = 20;
                break;
            case 'g':
            case 'G':
                shift = 30;
                break;
            default:
                break;
        }
        if (shift != 0) {
            text.remove_suffix(1);
            if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
                return std::nullopt;
            }
        }
    }
    if (shift >= static_cast<unsigned>(std::numeric_limits<T>::digits)) {
        return std::nullopt;
    }
    const std::optional<T> value = Traits<T>::Parse(text);
    if (!value || *value > (std::numeric_limits<T>::max() >> shift)) {
        return std::nullopt;
    }
    return static_cast<T>(*value << shift);
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

class ArgParser {
public:
    explicit ArgParser(std::string description = {}) : description_(std::move(description)) {}

    // --name=value / --name value, converted with Traits<T>. The current value
    // of `target` is the default and is shown by --help.
    template <class T>
        requires requires(std::string_view sv) {
            { Traits<T>::Parse(sv) } -> std::convertible_to<std::optional<T>>;
        }
    ArgParser& Option(std::string_view name, T& target, std::string_view help) {
        return Option(name, target, help,
                      [](std::string_view text) { return Traits<T>::Parse(text); });
    }

    // Same, with a custom converter: std::optional<T>(std::string_view text).
    // `target` is only assigned if the entire Parse() call succeeds.
    template <class T, class Convert>
        requires std::convertible_to<std::invoke_result_t<std::decay_t<Convert>&, std::string_view>,
                                     std::optional<T>>
    ArgParser& Option(std::string_view name, T& target, std::string_view help, Convert&& convert) {
        ValidateOptionName(name);
        Entry entry;
        entry.name = std::string(name);
        entry.help = std::string(help);
        entry.metavar = Metavar(name);
        if constexpr (requires { Traits<T>::Format(target); }) {
            entry.default_value = Traits<T>::Format(target);
        }
        entry.parse = [&target, conv = std::forward<Convert>(convert)](
                          std::string_view text) mutable -> CommitFn {
            std::optional<T> value = std::invoke(conv, text);
            if (!value) {
                return {};
            }
            return [&target, v = std::move(*value)]() mutable { target = std::move(v); };
        };
        entries_.push_back(std::move(entry));
        return *this;
    }

    // --name sets `target` to true. --name=value is rejected.
    ArgParser& Flag(std::string_view name, bool& target, std::string_view help) {
        ValidateOptionName(name);
        Entry entry;
        entry.name = std::string(name);
        entry.help = std::string(help);
        entry.is_flag = true;
        entry.parse = [&target](std::string_view) -> CommitFn {
            return [&target] { target = true; };
        };
        entries_.push_back(std::move(entry));
        return *this;
    }

    // Collect non-option arguments into `target`. Without this call they are
    // an error.
    ArgParser& Positionals(std::vector<std::string>& target, std::string_view metavar,
                           std::string_view help) {
        positionals_ = &target;
        positional_metavar_ = std::string(metavar);
        positional_help_ = std::string(help);
        return *this;
    }

    // Returns std::nullopt when the program should continue (only then are
    // registered targets updated), or the exit code it should return right
    // away: 0 after --help, 2 after a usage error (printed to `err`).
    [[nodiscard]] std::optional<int> Parse(int argc, const char* const* argv,
                                           std::FILE* out = stdout, std::FILE* err = stderr) {
        prog_ = (argc > 0 && argv != nullptr && argv[0] != nullptr) ? argv[0] : "program";
        if (argc > 1 && argv == nullptr) {
            return Fail("null argv", err);
        }

        std::vector<CommitFn> commits;
        std::vector<std::string> staged_positionals;
        bool options_done = false;

        for (int i = 1; i < argc; ++i) {
            if (argv[i] == nullptr) {
                return Fail("null argument in argv", err);
            }
            const std::string_view arg = argv[i];
            if (!options_done && arg == "--") {
                options_done = true;
                continue;
            }
            if (options_done || arg == "-" || !arg.starts_with('-')) {
                if (positionals_ == nullptr) {
                    return Fail(std::format("unexpected argument '{}'", arg), err);
                }
                staged_positionals.emplace_back(arg);
                continue;
            }
            if (!arg.starts_with("--")) {
                return Fail(std::format("unknown option '{}'", arg), err);
            }

            const std::string_view body = arg.substr(2);
            const std::size_t eq = body.find('=');
            const std::string_view name = body.substr(0, eq);
            if (name == "help") {
                if (eq != std::string_view::npos) {
                    return Fail("option '--help' takes no value", err);
                }
                PrintHelp(out);
                return 0;
            }

            Entry* entry = Find(name);
            if (entry == nullptr) {
                return Fail(std::format("unknown option '--{}'", name), err);
            }

            std::optional<std::string_view> value;
            if (eq != std::string_view::npos) {
                value = body.substr(eq + 1);
            }
            if (entry->is_flag) {
                if (value) {
                    return Fail(std::format("option '--{}' takes no value", name), err);
                }
                commits.push_back(entry->parse({}));
                continue;
            }
            if (!value) {
                if (i + 1 >= argc || argv[i + 1] == nullptr) {
                    return Fail(std::format("option '--{}' needs a value", name), err);
                }
                value = argv[++i];
            }
            CommitFn commit = entry->parse(*value);
            if (!commit) {
                return Fail(std::format("invalid value '{}' for option '--{}'", *value, name), err);
            }
            commits.push_back(std::move(commit));
        }

        for (CommitFn& commit : commits) {
            commit();
        }
        if (positionals_ != nullptr) {
            *positionals_ = std::move(staged_positionals);
        }
        return std::nullopt;
    }

    void PrintHelp(std::FILE* out) const {
        std::string text = std::format("Usage: {} [options]", prog_);
        if (positionals_ != nullptr) {
            text += std::format(" {}...", positional_metavar_);
        }
        text += '\n';
        if (!description_.empty()) {
            text += std::format("\n{}\n", description_);
        }

        std::vector<std::pair<std::string, std::string>> arg_rows;
        if (positionals_ != nullptr) {
            arg_rows.emplace_back(positional_metavar_, positional_help_);
        }

        std::vector<std::pair<std::string, std::string>> opt_rows;
        opt_rows.reserve(entries_.size() + 1U);
        for (const Entry& entry : entries_) {
            std::string left = "--" + entry.name;
            if (!entry.is_flag) {
                left += "=" + entry.metavar;
            }
            std::string right = entry.help;
            if (!entry.default_value.empty()) {
                if (!right.empty()) {
                    right += ' ';
                }
                right += std::format("(default: {})", entry.default_value);
            }
            opt_rows.emplace_back(std::move(left), std::move(right));
        }
        opt_rows.emplace_back("--help", "show this help and exit");

        std::size_t width = 0;
        for (const auto& row : arg_rows) {
            width = std::max(width, row.first.size());
        }
        for (const auto& row : opt_rows) {
            width = std::max(width, row.first.size());
        }

        if (!arg_rows.empty()) {
            text += "\nArguments:\n";
            for (const auto& [left, right] : arg_rows) {
                text += std::format("  {:<{}}  {}\n", left, width, right);
            }
        }
        text += "\nOptions:\n";
        for (const auto& [left, right] : opt_rows) {
            text += std::format("  {:<{}}  {}\n", left, width, right);
        }
        std::fputs(text.c_str(), out);
    }

private:
    using CommitFn = std::move_only_function<void()>;
    using ParseFn = std::move_only_function<CommitFn(std::string_view)>;

    struct Entry {
        std::string name;
        std::string help;
        std::string metavar;
        std::string default_value;
        bool is_flag = false;
        ParseFn parse;
    };

    void ValidateOptionName(std::string_view name) const {
        if (name.empty() || name == "help" || name.front() == '-' ||
            name.find_first_of("= \t\n\r") != std::string_view::npos) {
            throw std::invalid_argument(std::format("invalid option name '{}'", name));
        }
        if (Find(name) != nullptr) {
            throw std::invalid_argument(std::format("duplicate option '--{}'", name));
        }
    }

    // "stack-size" -> "STACK_SIZE"
    static std::string Metavar(std::string_view name) {
        std::string out(name);
        for (char& c : out) {
            if (c == '-') {
                c = '_';
            } else if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            }
        }
        return out;
    }

    [[nodiscard]] const Entry* Find(std::string_view name) const {
        for (const Entry& entry : entries_) {
            if (entry.name == name) {
                return &entry;
            }
        }
        return nullptr;
    }

    Entry* Find(std::string_view name) {
        for (Entry& entry : entries_) {
            if (entry.name == name) {
                return &entry;
            }
        }
        return nullptr;
    }

    int Fail(std::string_view message, std::FILE* err) const {
        const std::string text =
            std::format("{}: {}\nTry '{} --help' for more information.\n", prog_, message, prog_);
        std::fputs(text.c_str(), err);
        return 2;
    }

    std::string description_;
    std::string prog_ = "program";
    std::vector<Entry> entries_;
    std::vector<std::string>* positionals_ = nullptr;
    std::string positional_metavar_;
    std::string positional_help_;
};

}  // namespace argparse
