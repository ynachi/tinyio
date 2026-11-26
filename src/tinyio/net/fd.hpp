#pragma once

#include <unistd.h>

#include <utility>

namespace tinyio {

class UniqueFd {
private:
    int fd_ = -1;

public:
    UniqueFd() noexcept = default;

    explicit UniqueFd(const int fd) noexcept : fd_(fd) {}

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            Reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    ~UniqueFd() noexcept { Reset(); }

    [[nodiscard]] int Get() const noexcept { return fd_; }

    [[nodiscard]] bool Valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return Valid(); }

    void Reset(const int fd = -1) noexcept {
        // Same fd: never close-and-rehold (that would store a closed fd
        // and double-close it later).
        if (fd_ == fd) {
            return;
        }
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

    int Release() noexcept { return std::exchange(fd_, -1); }
};
}  // namespace tinyio