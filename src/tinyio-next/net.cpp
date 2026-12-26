#include "tinyio-next/net.hpp"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstring>

namespace tinyio::next {

Result<SocketAddress> SocketAddress::V4(std::uint16_t port, const char* ip) noexcept {
    SocketAddress out;
    out.raw.v4.sin_family = AF_INET;
    out.raw.v4.sin_port = htons(port);
    if (ip != nullptr && *ip != '\0') {
        if (::inet_pton(AF_INET, ip, &out.raw.v4.sin_addr) != 1) {
            return Err(std::errc::invalid_argument);
        }
    } else {
        out.raw.v4.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    out.len = sizeof(sockaddr_in);
    return out;
}

Result<SocketAddress> SocketAddress::V6(std::uint16_t port, const char* ip) noexcept {
    SocketAddress out;
    out.raw.v6.sin6_family = AF_INET6;
    out.raw.v6.sin6_port = htons(port);
    if (ip != nullptr && *ip != '\0') {
        if (::inet_pton(AF_INET6, ip, &out.raw.v6.sin6_addr) != 1) {
            return Err(std::errc::invalid_argument);
        }
    } else {
        out.raw.v6.sin6_addr = in6addr_any;
    }
    out.len = sizeof(sockaddr_in6);
    return out;
}

Result<SocketAddress> SocketAddress::Parse(std::uint16_t port, const char* ip) noexcept {
    const bool ipv6 = ip != nullptr && std::strchr(ip, ':') != nullptr;
    return ipv6 ? V6(port, ip) : V4(port, ip);
}

std::uint16_t SocketAddress::Port() const noexcept {
    if (raw.sa.sa_family == AF_INET) {
        return ntohs(raw.v4.sin_port);
    }
    if (raw.sa.sa_family == AF_INET6) {
        return ntohs(raw.v6.sin6_port);
    }
    return 0;
}

std::string SocketAddress::Ip() const {
    std::array<char, INET6_ADDRSTRLEN> buf{};
    if (raw.sa.sa_family == AF_INET) {
        if (::inet_ntop(AF_INET, &raw.v4.sin_addr, buf.data(),
                        static_cast<socklen_t>(buf.size())) != nullptr) {
            return {buf.data()};
        }
    } else if (raw.sa.sa_family == AF_INET6) {
        if (::inet_ntop(AF_INET6, &raw.v6.sin6_addr, buf.data(),
                        static_cast<socklen_t>(buf.size())) != nullptr) {
            return {buf.data()};
        }
    }
    return {};
}

Result<UniqueFd> TcpListen(const SocketAddress& addr, int backlog, bool reuse_port) noexcept {
    if (addr.len == 0) {
        return Err(std::errc::invalid_argument);
    }
    const int raw_fd = ::socket(addr.Family(), SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (raw_fd < 0) {
        return Errno(errno);
    }
    UniqueFd sock{raw_fd};

    constexpr int k_one = 1;
    if (::setsockopt(sock.Get(), SOL_SOCKET, SO_REUSEADDR, &k_one, sizeof(k_one)) < 0 ||
        ::setsockopt(sock.Get(), IPPROTO_TCP, TCP_NODELAY, &k_one, sizeof(k_one)) < 0 ||
        (reuse_port &&
         ::setsockopt(sock.Get(), SOL_SOCKET, SO_REUSEPORT, &k_one, sizeof(k_one)) < 0)) {
        return Errno(errno);
    }
    if (::bind(sock.Get(), addr.Data(), addr.Len()) < 0 || ::listen(sock.Get(), backlog) < 0) {
        return Errno(errno);
    }
    return sock;
}

}  // namespace tinyio::next
