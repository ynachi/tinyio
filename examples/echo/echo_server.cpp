#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>

#include "tinyio/fd.hpp"
#include "tinyio/logging.hpp"
#include "tinyio/net.hpp"
#include "tinyio/runtime.hpp"

void HandleClient(tinyio::Runtime& rt, tinyio::UniqueFd fd) {
    std::array<std::byte, 4096> buf;
    auto recv = rt.Recv(fd, buf);
    if (!recv) {
        if (recv.error() != std::errc::timed_out) {
            TINYIO_LOG(error, "failed to read from client: {}", tinyio::ErrorMessage(recv.error()));
            (void)rt.Close(std::move(fd));
            return;
        }
    }

    // write back
    auto sent = rt.Send(fd, std::span{buf}.first(*recv));
    if (!sent) {
        TINYIO_LOG(error, "failed to send to the client: {}", tinyio::ErrorMessage(sent.error()));
    }

    (void)rt.Close(std::move(fd));
}

void Server(tinyio::Runtime& rt, std::stop_token st, std::string ip, uint16_t port) {
    auto addr = tinyio::SocketAddress::Parse(port, ip.c_str());
    if (!addr) {
        TINYIO_LOG(error, "invalid address '{}': {}", ip, tinyio::ErrorMessage(addr.error()));
        return;
    }

    auto listener = tinyio::TcpListen(*addr, 4096, true);
    if (!listener) {
        TINYIO_LOG(error, "failed to listen on '{}': {}", ip,
                   tinyio::ErrorMessage(listener.error()));
        return;
    }

    while (!st.stop_requested()) {
        auto client = rt.Accept(*listener);
        if (!client) {
            if (client.error() == std::errc::timed_out) {
                continue;
            }
            TINYIO_LOG(error, "client accept error: {}", tinyio::ErrorMessage(client.error()));
            continue;
        }

        if (!rt.Spawn(
                [&rt, fd = std::move(*client)]() mutable { HandleClient(rt, std::move(fd)); })) {
            TINYIO_LOG(warn, "max_fibers reached, dropping client");
        }
    }
}

int main() {}
