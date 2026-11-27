#pragma once

#include "tinyio/net/fd.hpp"
#include "tinyio/net/net.hpp"

namespace tinyio {
struct TcpListener {
    /// @brief Creates, binds, and listens on a socket with high-performance defaults.
    ///
    /// Sets SO_REUSEADDR, TCP_NODELAY (inherited by accepted clients) and
    /// O_NONBLOCK. Does not set SO_REUSEPORT: a second listener on the same
    /// port fails with EADDRINUSE. Use BindShared() to share the port.
    /// @param addr The SocketAddress to bind to (IPv4 or IPv6)
    /// @param backlog Pending connection queue size (default: 4096)
    /// @return Result<UniqueFd> with the listening socket or error
    static Result<UniqueFd> Bind(const SocketAddress& addr, int backlog = 4096);

    /// @brief Convenience overload that automatically detects IPv4 vs IPv6.
    /// @param port Port number in host byte order
    /// @param ip IP string (e.g., "0.0.0.0", "127.0.0.1", or "::1").
    ///           Defaults to nullptr (INADDR_ANY / 0.0.0.0).
    /// @param backlog Pending connection queue size
    /// @return Result<UniqueFd> with the listening socket or error
    static Result<UniqueFd> Bind(std::uint16_t port, const char* ip = nullptr, int backlog = 4096);

    /// @brief Like Bind(), plus SO_REUSEPORT: every listener bound this way on
    /// the same address and port gets its own accept queue, and the kernel
    /// spreads new connections across them. This is how each worker thread gets
    /// its own listener. Only sockets of the same user that also set
    /// SO_REUSEPORT can join, but any of them silently takes a share of the
    /// connections, so use it only when the port is meant to be shared.
    static Result<UniqueFd> BindShared(const SocketAddress& addr, int backlog = 4096);

    /// @brief BindShared() with the IPv4/IPv6 detection of Bind(port, ip).
    static Result<UniqueFd> BindShared(std::uint16_t port, const char* ip = nullptr,
                                       int backlog = 4096);
};
}  // namespace tinyio
