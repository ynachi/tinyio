#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyio/logging.hpp"
#include "tinyio/net/tcp_listener.hpp"
#include "tinyio/runtime/runtime.hpp"

#include "argparse.hpp"

namespace {
std::atomic_bool g_stop_requested{false};

constexpr std::string_view kHttpResponse =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 16\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
    "Hello, io_uring!";

struct Options {
    uint16_t port = 8080;
    size_t workers = 4;
    size_t stack_size = 64 * 1024;
};

void signal_handler(int) { g_stop_requested.store(true, std::memory_order_relaxed); }

// Fills `opts`. Returns the exit code when the program must stop right away
// (--help, or a usage error already reported on stderr).
std::optional<int> parse_args(int argc, char** argv, Options& opts) {
    argparse::ArgParser args("Keep-alive HTTP benchmark server.");
    args.Option("port", opts.port, "port to listen on")
        .Option("workers", opts.workers, "worker threads")
        .Option("stack-size", opts.stack_size, "fiber stack size in bytes");
    if (auto exit_code = args.Parse(argc, argv)) {
        return exit_code;
    }
    if (opts.workers == 0 || opts.stack_size == 0) {
        throw std::invalid_argument("workers and stack-size must be positive");
    }
    return std::nullopt;
}

tinyio::Result<void> write_all(tinyio::IO& fio, tinyio::UniqueFd& fd,
                               std::span<const std::byte> data) {
    while (!data.empty()) {
        TRY(written, fio.Write(fd, data));
        if (written == 0) {
            return tinyio::Error::FailErrno(EIO, "write");
        }
        data = data.subspan(written);
    }
    return {};
}

void handle_client(tinyio::IO& fio, int raw_fd) {
    tinyio::UniqueFd client_fd{raw_fd};
    std::byte buf[4096];
    const auto response = std::as_bytes(std::span{kHttpResponse.data(), kHttpResponse.size()});

    while (!g_stop_requested.load(std::memory_order_relaxed)) {
        auto read_res = fio.Read(client_fd, std::span{buf});
        if (!read_res || *read_res == 0) {
            return;
        }

        auto write_res = write_all(fio, client_fd, response);
        if (!write_res) {
            return;
        }
    }
}

void accept_loop(tinyio::IO& worker, uint16_t port, size_t stack_size) {
    auto listener = tinyio::TcpListener::Bind(port, "0.0.0.0", 4096);
    if (!listener) {
        std::cerr << "bind failed: " << listener.error().Message() << '\n';
        return;
    }

    tinyio::UniqueFd server_fd = std::move(*listener);
    while (!g_stop_requested.load(std::memory_order_relaxed)) {
        auto client_res = worker.Accept(server_fd);
        if (!client_res) {
            if (!g_stop_requested.load(std::memory_order_relaxed)) {
                std::cerr << "accept failed: " << client_res.error().Message() << '\n';
            }
            return;
        }

        const int raw_fd = client_res->Release();
        (void)worker.Spawn([raw_fd](tinyio::IO& fio) noexcept { handle_client(fio, raw_fd); });
    }
}
}  // namespace

int main(int argc, char** argv) {
    try {
        Options opts;
        if (auto exit_code = parse_args(argc, argv, opts)) {
            return *exit_code;
        }
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);
        std::signal(SIGPIPE, SIG_IGN);

        std::vector<std::jthread> threads;
        std::vector<std::stop_source> stop_sources;

        std::cout << "tinyio_http_bench listening on port " << opts.port
                  << " workers=" << opts.workers << " stack_size=" << opts.stack_size << '\n';

        for (size_t i = 0; i < opts.workers; ++i) {
            stop_sources.emplace_back();
            auto st = stop_sources.back().get_token();
            threads.emplace_back([i, opts, st] {
                tinyio::IoOptions io_opts;
                io_opts.stack_size = opts.stack_size;
                tinyio::IO worker(i, io_opts);

                (void)worker.Spawn([opts](tinyio::IO& io) noexcept {
                    accept_loop(io, opts.port, opts.stack_size);
                });

                worker.Run(st);
            });
        }

        while (!g_stop_requested.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        for (auto& source : stop_sources) {
            source.request_stop();
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
