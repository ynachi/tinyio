#pragma once

#include <sstream>
#include <string>

#include "tinyio/logging.hpp"

namespace tinyio::detail {

class CheckFailure {
public:
    CheckFailure(const char* file, const int line, const char* expr) noexcept
        : file_(file), line_(line) {
        try {
            stream_ << "Check failed: " << expr << ' ';
        } catch (...) {
        }
    }

    CheckFailure(const CheckFailure&) = delete;
    CheckFailure& operator=(const CheckFailure&) = delete;
    CheckFailure(CheckFailure&&) = delete;
    CheckFailure& operator=(CheckFailure&&) = delete;

    template <typename T>
    CheckFailure& operator<<(const T& value) {
        stream_ << value;
        return *this;
    }

    ~CheckFailure() noexcept {
        std::string msg;
        try {
            msg = stream_.str();
        } catch (...) {
            msg = "Check failed";
        }
        Fatal(file_, line_, msg);
    }

private:
    const char* file_;
    int line_;
    std::ostringstream stream_;
};

struct CheckVoidify {
    void operator&(const CheckFailure&) const noexcept {}
};

}  // namespace tinyio::detail

#define TINYIO_CHECK(cond)                      \
    (cond) ? static_cast<void>(0)               \
           : ::tinyio::detail::CheckVoidify{} & \
                 ::tinyio::detail::CheckFailure(__FILE__, __LINE__, #cond)
