#pragma once

#include <cassert>
#include <expected>
#include <string>
#include <system_error>

namespace tinyio::next {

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

}  // namespace tinyio::next
