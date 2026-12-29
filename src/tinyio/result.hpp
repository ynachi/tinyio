#pragma once

#include <cassert>
#include <expected>
#include <string>
#include <system_error>
#include <utility>

namespace tinyio {

template <class T>
using Result = std::expected<T, std::errc>;

[[nodiscard]] constexpr std::unexpected<std::errc> Err(std::errc e) noexcept {
    return std::unexpected(e);
}

// Expects a positive errno (e.g. `errno` or `-cqe->res`).
[[nodiscard]] constexpr std::unexpected<std::errc> Errno(int err) noexcept {
    assert(err > 0);
    return std::unexpected(static_cast<std::errc>(err));
}

[[nodiscard]] inline std::string ErrorMessage(std::errc e) {
    return std::make_error_code(e).message();
}

}  // namespace tinyio

// Unwraps a Result<T> (or std::expected<T, E>), returning early with the error
// on failure. Works uniformly for value-returning (`auto x = TINYIO_TRY(op);`)
// and void-returning (`TINYIO_TRY(void_op);`) expressions.
#define TINYIO_TRY(expr)                                                                  \
    __extension__({                                                                       \
        _Pragma("GCC diagnostic push")                                                    \
            _Pragma("GCC diagnostic ignored \"-Wshadow\"") auto&& tinyio_try_res _Pragma( \
                "GCC diagnostic pop") = (expr);                                           \
        if (!tinyio_try_res) [[unlikely]] {                                               \
            return ::std::unexpected(                                                     \
                ::std::forward<decltype(tinyio_try_res)>(tinyio_try_res).error());        \
        }                                                                                 \
        *::std::forward<decltype(tinyio_try_res)>(tinyio_try_res);                        \
    })
