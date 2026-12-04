//
// Simple echo server to demonstrate a concurrent, single threaded network server
// The code looks blocking but is in fact, non-blocking
// Demonstrate
//  - timeout
//  - error management
#include <sys/uio.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <span>
#include <string>

#include "tinyio/tinyio.hpp"

#include "argparse.hpp"

using tinyio::IO;
using tinyio::Result;
using tinyio::UniqueFd;

using namespace std::chrono_literals;

namespace {
struct Options {
    std::string ip = "0.0.0.0";
    uint16_t port = 8080;
};

Options g_opts;

Result<void> SendAll(IO& io, const UniqueFd& fd, const void* data, size_t len) noexcept {
    const auto* ptr = static_cast<const std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = const_cast<std::byte*>(ptr), .iov_len = len};
        TRY(sent, io.Send(fd, std::span{&iov, 1}));
        if (sent == 0) {
            return tinyio::Error::FailErrno(EIO, "send_all");
        }
        ptr += sent;
        len -= sent;
    }
    return {};
}

Result<void> HandleClient(IO& io, UniqueFd client) {
    std::byte buf[4096];
    const iovec recv_iov{.iov_base = buf, .iov_len = sizeof(buf)};
    while (true) {
        // Looks blocking yet asynchronous
        // TRY_LOG_ERR, unwrap the value if any or log the error and propagate it to
        // the caller. Why is it useful here ? Because the log line would point us to
        // this exact source location which caused the error, giving us plenty of
        // context to debug.
        // Note: if this fails, the function will exit and the UniqueFd close will not run.
        // But the fd destructor will close it anyway synchronously.
        TRY_LOG_ERR(n, io.Recv(client, std::span{&recv_iov, 1}), "failed to read from client");

        if (n == 0) {
            TINYIO_LOG(info, "client disconnected");
            break;
        }

        // another way to manage error
        if (auto err = SendAll(io, client, buf, n); !err.has_value()) {
            TINYIO_LOG(error, "failed to write to client, err = [{}] {}", err.error().Context(),
                       err.error().Message());
            break;
        }
    }

    TRY_LOG_ERR_VOID(io.Close(std::move(client)), "failed to close client fd");
    return {};
}

void ServerLoop(IO& io) noexcept {
    // closed by the destructor.
    const auto listener = tinyio::TcpListener::Bind(g_opts.port, g_opts.ip.c_str());
    if (!listener) {
        TINYIO_LOG(error, "failed to bind tcp listener: {}", g_opts.port);
        TINYIO_LOG(error, "[{}] {}", listener.error().Context(), listener.error().Message());
        return;
    }

    while (true) {
        // Timeout in action, if no client after 30s, we just kill the server
        auto client = io.Timeout(30s).Accept(*listener);
        if (!client) {
            TINYIO_LOG(error, "failed to accept connexion: {}", g_opts.port);
            TINYIO_LOG(error, "[{}] {}", client.error().Context(), client.error().Message());
            return;
        }

        if (auto err = io.Spawn([c = std::move(*client)](IO& nio) mutable noexcept -> Result<void> {
                return HandleClient(nio, std::move(c));
            });
            !err.has_value()) {
            TINYIO_LOG(error, "failed to accept client: [{}] {}", err.error().Context(),
                       err.error().Message());
        }
    }
}
}  // namespace

int main(const int argc, char** argv) {
    tinyio::SetLogLevel(tinyio::LogLevel::info);
    argparse::ArgParser args("Single-threaded echo server.");
    args.Option("ip", g_opts.ip, "address to bind")
        .Option("port", g_opts.port, "port to listen on");
    if (const auto exit_code = args.Parse(argc, argv)) {
        return *exit_code;
    }

    TINYIO_LOG(info, "listening on {}:{}", g_opts.ip, g_opts.port);

    IO io{0, tinyio::IoOptions{}};

    if (auto res = io.Spawn(ServerLoop); !res.has_value()) {
        TINYIO_LOG(error, "failed to spawn server: [{}] {}", res.error().Context(),
                   res.error().Message());
        std::abort();
    }

    // accept fiber never exits: Ctrl-C to quit
    io.RunUntilDone();
}
