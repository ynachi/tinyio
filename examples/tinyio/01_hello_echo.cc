//
// Simple echo server to demonstrate a concurrent, single threaded network server
// The code looks blocking but is in fact, non-blocking
// Demonstrate
//  - timeout
//  - error management
#include <chrono>
#include <cstdlib>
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

Result<void> write_all(IO& fio, const UniqueFd& fd, std::span<const std::byte> data) {
    while (!data.empty()) {
        TRY_LOG_ERR(written, fio.Write(fd, data), "failed to write to client");
        if (written == 0) {
            return tinyio::Error::FailErrno(EIO, "write");
        }
        data = data.subspan(written);
    }
    return {};
}

Result<void> handle_client(IO& io, UniqueFd client) {
    std::byte buf[4096];
    while (true) {
        // Looks blocking yet asynchronous
        // TRY_LOG_ERR, unwrap the value if any or log the error and propagate it to
        // the caller. Why is it useful here ? Because the log line would point us to
        // this exact source location which caused the error, giving us plenty of
        // context to debug.
        // Note: if this fails, the function will exit and the UniqueFd close will not run.
        // But the fd destructor will close it anyway synchronously.
        TRY_LOG_ERR(n, io.Read(client, buf), "failed to read from client");

        if (n == 0) {
            TINYIO_LOG(info, "client disconnected");
            break;
        }

        // another way to manage error
        if (auto err = write_all(io, client, std::span<const std::byte>(buf).first(n));
            !err.has_value()) {
            TINYIO_LOG(error, "failed to write to client, err = [{}] {}", err.error().Context(),
                       err.error().Message());
            break;
        }
    }

    TRY_LOG_ERR_VOID(io.Close(std::move(client)), "failed to close client fd");
    return {};
}

void server_loop(IO& io) noexcept {
    // closed by the destructor.
    const auto listener = tinyio::TcpListener::Bind(g_opts.port, g_opts.ip.c_str());
    if (!listener) {
        TINYIO_LOG(error, "failed to bind tcp listener: {}", g_opts.port);
        TINYIO_LOG(error, "[{}] {}", listener.error().Context(), listener.error().Message());
        return;
    }

    while (true) {
        // Timeout in action, if no client after 30s, we just kill the server
        auto client = io.Accept(*listener, tinyio::k_default_accept_flags, 30s);
        if (!client) {
            TINYIO_LOG(error, "failed to accept connexion: {}", g_opts.port);
            TINYIO_LOG(error, "[{}] {}", client.error().Context(), client.error().Message());
            return;
        }

        if (auto err = io.Spawn([c = std::move(*client)](IO& nio) mutable noexcept -> Result<void> {
                return handle_client(nio, std::move(c));
            });
            !err.has_value()) {
            TINYIO_LOG(error, "failed to accept client: [{}] {}", err.error().Context(),
                       err.error().Message());
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    tinyio::SetLogLevel(tinyio::LogLevel::info);
    argparse::ArgParser args("Single-threaded echo server.");
    args.Option("ip", g_opts.ip, "address to bind")
        .Option("port", g_opts.port, "port to listen on");
    if (auto exit_code = args.Parse(argc, argv)) {
        return *exit_code;
    }

    TINYIO_LOG(info, "listening on {}:{}", g_opts.ip, g_opts.port);

    IO io{0, tinyio::IoOptions{}};

    if (auto res = io.Spawn(server_loop); !res.has_value()) {
        TINYIO_LOG(error, "failed to spawn server: [{}] {}", res.error().Context(),
                   res.error().Message());
        std::abort();
    }

    // accept fiber never exits: Ctrl-C to quit
    io.RunUntilDone();
}
