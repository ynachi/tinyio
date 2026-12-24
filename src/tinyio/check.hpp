#pragma once

#include <sstream>
#include <string>

#include "tinyio/logging.hpp"

namespace tinyio::detail {

class CheckFailure {
public:
    [[gnu::cold, gnu::noinline]] static CheckFailure& Create(const char* file, int line,
                                                             const char* expr) noexcept;

    CheckFailure(const CheckFailure&) = delete;
    CheckFailure& operator=(const CheckFailure&) = delete;
    CheckFailure(CheckFailure&&) = delete;
    CheckFailure& operator=(CheckFailure&&) = delete;

    template <typename T>
    CheckFailure& operator<<(const T& value) noexcept {
        try {
            stream_ << value;
        } catch (...) {
        }
        return *this;
    }

    [[noreturn, gnu::cold, gnu::noinline]] void Abort() noexcept;

private:
    CheckFailure(const char* file, int line, const char* expr) noexcept;
    ~CheckFailure() noexcept = default;

    const char* file_;
    int line_;
    std::ostringstream stream_;
};

struct CheckVoidify {};

[[noreturn, gnu::always_inline]] inline void operator&(CheckVoidify,
                                                       CheckFailure& failure) noexcept {
    failure.Abort();
}

}  // namespace tinyio::detail

#define TINYIO_CHECK(cond)                                             \
    __builtin_expect(static_cast<bool>(cond), 1)                       \
        ? static_cast<void>(0)                                         \
        : ::tinyio::detail::CheckVoidify{} &                           \
              ::tinyio::detail::CheckFailure::Create(__FILE__, __LINE__, #cond)
