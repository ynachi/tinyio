#include "tinyio/net/tcp_listener.hpp"

#include <sys/socket.h>

#include "tinyio/error.hpp"

namespace tinyio {
namespace {

Result<UniqueFd> Listen(const SocketAddress& addr, const int backlog, const bool reuse_port) {
    // Create the raw socket
    const int raw_fd = ::socket(addr.addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (raw_fd < 0) {
        return Error::FailErrno(errno, "socket");
    }

    // Immediately wrap in your RAII Fd primitive
    UniqueFd sock{raw_fd};

    // Reuse your variadic SetOptions!
    // Note: TCP_NODELAY set on a listening socket is inherited by accepted clients in
    // Linux.
    if (auto r = SetSocketOptions(sock, sock_opt::ReuseAddr{true}, sock_opt::NoDelay{true},
                                  sock_opt::NonBlocking{true});
        !r) {
        return std::unexpected(r.error());
    }
    // Opt-in only: with SO_REUSEPORT, another listener on the port shares
    // the connections instead of failing with EADDRINUSE.
    if (reuse_port) {
        if (auto r = SetSocketOptions(sock, sock_opt::ReusePort{true}); !r) {
            return std::unexpected(r.error());
        }
    }

    // Explicit bind
    if (::bind(sock.Get(), addr.Get(), addr.addrlen) < 0) {
        return Error::FailErrno(errno, "bind");
    }

    // Start listening
    if (::listen(sock.Get(), backlog) < 0) {
        return Error::FailErrno(errno, "listen");
    }

    return sock;
}

Result<SocketAddress> ParseAddress(const uint16_t port, const char* ip) {
    // An IPv6 literal contains ':'; anything else is treated as IPv4.
    const bool ipv6 = ip != nullptr && std::string_view(ip).find(':') != std::string_view::npos;
    return ipv6 ? SocketAddress::V6(port, ip) : SocketAddress::V4(port, ip);
}

}  // namespace

Result<UniqueFd> TcpListener::Bind(const SocketAddress& addr, const int backlog) {
    return Listen(addr, backlog, false);
}

Result<UniqueFd> TcpListener::Bind(const uint16_t port, const char* ip, const int backlog) {
    TRY(const addr, ParseAddress(port, ip));
    return Listen(addr, backlog, false);
}

Result<UniqueFd> TcpListener::BindShared(const SocketAddress& addr, const int backlog) {
    return Listen(addr, backlog, true);
}

Result<UniqueFd> TcpListener::BindShared(const uint16_t port, const char* ip, const int backlog) {
    TRY(const addr, ParseAddress(port, ip));
    return Listen(addr, backlog, true);
}
}  // namespace tinyio