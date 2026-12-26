#pragma once
// Compact IPv4/IPv6 socket address (32 bytes) and synchronous TCP listener setup.
// Listeners do NOT set O_NONBLOCK: io_uring runs socket ops asynchronously
// without it, whereas O_NONBLOCK makes fixed-buffer reads return EAGAIN early.

#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdint>
#include <string>

#include "tinyio-next/fd.hpp"
#include "tinyio-next/result.hpp"

namespace tinyio::next {

struct SocketAddress {
    union Storage {
        sockaddr sa;
        sockaddr_in v4;
        sockaddr_in6 v6;
    } raw{};
    socklen_t len = 0;

    SocketAddress() noexcept = default;

    // nullptr (or "") binds wildcard (0.0.0.0 / ::). Rejects bad literals with
    // invalid_argument so a typo never silently degrades into a wildcard bind.
    [[nodiscard]] static Result<SocketAddress> V4(std::uint16_t port,
                                                  const char* ip = nullptr) noexcept;
    [[nodiscard]] static Result<SocketAddress> V6(std::uint16_t port,
                                                  const char* ip = nullptr) noexcept;
    [[nodiscard]] static Result<SocketAddress> Parse(std::uint16_t port,
                                                     const char* ip = nullptr) noexcept;

    [[nodiscard]] int Family() const noexcept { return raw.sa.sa_family; }
    [[nodiscard]] const sockaddr* Data() const noexcept { return &raw.sa; }
    [[nodiscard]] sockaddr* MutableData() noexcept { return &raw.sa; }
    [[nodiscard]] socklen_t Len() const noexcept { return len; }

    [[nodiscard]] std::uint16_t Port() const noexcept;
    [[nodiscard]] std::string Ip() const;
};

static_assert(sizeof(SocketAddress) == 32);

[[nodiscard]] Result<UniqueFd> TcpListen(const SocketAddress& addr, int backlog = 4096,
                                         bool reuse_port = false) noexcept;

}  // namespace tinyio::next
