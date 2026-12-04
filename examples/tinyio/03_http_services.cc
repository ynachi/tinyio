// curl -v http://127.0.0.1:8080/
// curl -v --http1.1 -H 'Connection: close' http://127.0.0.1:8080/
//  printf 'GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n' | nc 127.0.0.1
//  8080

#include <sys/uio.h>

#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <iostream>
#include <span>
#include <string_view>
#include <thread>

#include "tinyio/tinyio.hpp"

using std::byte;

using namespace tinyio;

namespace {
volatile std::sig_atomic_t g_stop_requested = 0;

void SignalHandler(int) { g_stop_requested = 1; }
}  // namespace

// A static, valid HTTP/1.1 response with keep-alive
constexpr std::string_view k_http_response =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 16\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
    "Hello, io_uring!";

static Result<void> SendAll(IO& fio, const UniqueFd& fd, const void* data, size_t len) noexcept {
    const auto* ptr = static_cast<const byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = const_cast<byte*>(ptr), .iov_len = len};
        TRY(sent, fio.Send(fd, std::span{&iov, 1}));
        if (sent == 0) {
            return Error::FailErrno(EIO, "send_all");
        }
        ptr += sent;
        len -= sent;
    }
    return {};
}

// Handle a single client connection
static Result<void> HandleClient(IO& fio, UniqueFd client_fd) noexcept {
    std::array<byte, 1024> buf;
    const iovec recv_iov{.iov_base = buf.data(), .iov_len = buf.size()};

    while (true) {
        TRY_LOG_ERR(r_n, fio.Recv(client_fd, std::span{&recv_iov, 1}),
                    "failed to read from client");

        if (r_n == 0) {
            break;
        }

        if (auto res = SendAll(fio, client_fd, k_http_response.data(), k_http_response.size());
            !res) {
            TINYIO_LOG(error, "failed to write response: [{}] {}", res.error().Context(),
                       res.error().Message());
            break;
        }
    }

    return {};
}

// Accept incoming connections on a single worker
static Result<void> ServerLoop(IO& fio, uint16_t port) {
    TRY_LOG_ERR(server_fd, TcpListener::BindShared(port, "0.0.0.0", 4096), "failed to bind");

    TINYIO_LOG(info, "[Worker {}] Listening on http://0.0.0.0:{}", fio.Id(), port);

    // Accept until the runtime stops (Accept then fails with ECANCELED). Each
    // client gets its own fiber.
    while (true) {
        auto client_fd_res = fio.Accept(server_fd);
        if (!client_fd_res) {
            if (fio.Stopping()) {
                return {};
            }
            TINYIO_LOG(error, "Accept failed: [{}] {}", client_fd_res.error().Context(),
                       client_fd_res.error().Message());
            continue;
        }

        (void)fio.Spawn([client_fd = std::move(*client_fd_res)](IO& client_fio) mutable noexcept {
            if (auto res = HandleClient(client_fio, std::move(client_fd)); !res) {
                TINYIO_LOG(error, "Client handler failed: [{}] {}", res.error().Context(),
                           res.error().Message());
            }
        });
    }
}

int main() {
    tinyio::SetLogLevel(tinyio::LogLevel::info);
    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);
    // Ignore SIGPIPE to prevent the server from crashing when clients abruptly disconnect
    std::signal(SIGPIPE, SIG_IGN);

    constexpr size_t num_threads = 4;
    constexpr uint16_t port = 8080;

    std::vector<std::jthread> threads;
    std::vector<std::stop_source> stop_sources;

    std::cout << "HTTP Server starting. Press Ctrl+C to stop.\n";

    // Parallel accept on all workers (BindShared sets SO_REUSEPORT, which lets
    // every thread bind the same port)
    for (std::uint32_t i = 0; i < num_threads; ++i) {
        stop_sources.emplace_back();
        auto st = stop_sources.back().get_token();

        // Launch a new OS thread for each worker
        threads.emplace_back([i, st] {
            IoOptions opts{.sq_entries = 4096};
            IO worker(i, opts);

            // Spawn the initial accept loop fiber onto this worker
            (void)worker.Spawn([](IO& fio) noexcept {
                if (auto res = ServerLoop(fio, port); !res) {
                    TINYIO_LOG(error, "Server loop failed: [{}] {}", res.error().Context(),
                               res.error().Message());
                }
            });

            // Start the I/O event loop (blocks until the stop token is triggered)
            worker.Run(st);
        });
    }

    std::cout << "HTTP Server running on http"
                 "://127.0.0.1:"
              << port << "\n";

    // Wait for SIGINT / SIGTERM
    while (g_stop_requested == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "Shutting down workers...\n";

    // Trigger the stop token for all workers, cleanly interrupting the loops
    for (auto& source : stop_sources) {
        source.request_stop();
    }

    // std::jthread automatically joins on destruction, but we clear explicitly here
    threads.clear();

    std::cout << "Server shutdown complete. Goodbye!\n";
    return 0;
}
