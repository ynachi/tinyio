#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyio/check.hpp"
#include "tinyio/fd.hpp"
#include "tinyio/fixed_buffer.hpp"
#include "tinyio/logging.hpp"
#include "tinyio/net.hpp"
#include "tinyio/result.hpp"
#include "tinyio/runtime.hpp"

#include "argparse.hpp"

// A static, valid HTTP/1.1 response with keep-alive
constexpr std::string_view k_http_response =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 16\r\n"
    "Connection: keep-alive\r\n"
    "\r\n"
    "Hello, io_uring!";

tinyio::Result<void> HandleClient(tinyio::Runtime& rt, std::stop_token st, tinyio::UniqueFd fd) {
    const auto response = std::as_bytes(std::span{k_http_response});
    std::array<std::byte, 4096> buf;

    while (!st.stop_requested()) {
        auto recv = TINYIO_TRY(rt.Recv(fd, buf, 0));
        if (recv == 0) {
            TINYIO_LOG(debug, "connection closed by user");
            break;
        }
        TINYIO_LOG(debug, "Received {} bytes", recv);

        auto sent = TINYIO_TRY(rt.Send(fd, response));
        TINYIO_LOG(debug, "Sent {} bytes", sent);
    }

    (void)rt.Close(std::move(fd));
    return {};
}

std::jthread Server(const tinyio::SocketAddress bind_addr, std::stop_token st) {
    return std::jthread([bind_addr, st] {
        // Listen to addr first
        auto listener = tinyio::TcpListen(bind_addr, 4096, true);
        if (!listener) {
            TINYIO_LOG(error, "failed to listen on '{}:{}': {}", bind_addr.Ip(), bind_addr.Port(),
                       tinyio::ErrorMessage(listener.error()));
            return;
        }

        // Create the ring, demo custom configs
        tinyio::RuntimeConfig cfg{
            .max_fibers = 20000,
            .ring_cfg{.sq_entries = 8192, .cq_entries = 30000},
            //.buffer_pools = tinyio::BufferPoolConfig{}.Set(tinyio::SizeClass::K4, 4)
        };

        tinyio::Runtime rt(cfg);

        // Its fatal to not be able to spawn the stop waiter
        TINYIO_CHECK(rt.Spawn([&] {
            if (rt.WaitForStop()) {
                auto cancelled = rt.CancelAll();
                if (!cancelled) {
                    TINYIO_LOG(error, "failed to cancel TCP listener: {}",
                               tinyio::ErrorMessage(cancelled.error()));
                    return;
                }
                TINYIO_LOG(debug, "cancelled {} io operations", *cancelled);
            }
        }));

        // Fatal to not be able to start the main fiber
        TINYIO_CHECK(rt.Spawn([&] {
            while (!st.stop_requested()) {
                auto client = rt.Accept(*listener);
                if (!client) {
                    if (client.error() == std::errc::operation_canceled) {
                        break;
                    }
                    TINYIO_LOG(error, "client accept error: {}",
                               tinyio::ErrorMessage(client.error()));
                    continue;
                }

                if (st.stop_requested()) {
                    break;
                }

                if (!rt.Spawn([&rt, st, fd = std::move(*client)]() mutable {
                        if (auto res = HandleClient(rt, st, std::move(fd));
                            !res && res.error() != std::errc::operation_canceled) {
                            TINYIO_LOG(warn, "client error: {}", tinyio::ErrorMessage(res.error()));
                        }
                    })) {
                    TINYIO_LOG(warn, "max_fibers reached, dropping client");
                }
            }
        }));

        rt.Run(st);
    });
}

int main(int argc, char* argv[]) {
    std::string ip = "0.0.0.0";
    std::uint16_t port = 8080;
    std::uint16_t threads = static_cast<std::uint16_t>(std::clamp<unsigned>(
        std::thread::hardware_concurrency(), 1U, std::numeric_limits<std::uint16_t>::max()));
    tinyio::RuntimeConfig cfg{};
    bool verbose = false;

    argparse::ArgParser args("Multithreaded tinyio TCP echo server.");
    args.Option("ip", ip, "address to bind")
        .Option("port", port, "port to listen on")
        .Option("threads", threads, "number of worker threads")
        .Option("max-fibers", cfg.max_fibers, "max concurrent fibers per thread")
        .Flag("verbose", verbose, "enable debug logging");

    if (const auto exit_code = args.Parse(argc, argv)) {
        return *exit_code;
    }
    if (threads == 0 || cfg.max_fibers == 0) {
        TINYIO_LOG(error, "threads and max-fibers must be > 0");
        return 2;
    }
    if (verbose) {
        tinyio::SetLogLevel(tinyio::LogLevel::debug);
    }

    auto addr = tinyio::SocketAddress::Parse(port, ip.c_str());
    if (!addr) {
        TINYIO_LOG(error, "invalid address '{}': {}", ip, tinyio::ErrorMessage(addr.error()));
        return 1;
    }

    // Block SIGINT/SIGTERM before spawning workers so all threads inherit the mask
    // and main() handles shutdown synchronously via sigwait().
    sigset_t sigmask{};
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGINT);
    sigaddset(&sigmask, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigmask, nullptr);

    std::stop_source stop;
    std::vector<std::jthread> workers;
    workers.reserve(threads);
    for (std::uint16_t i = 0; i < threads; ++i) {
        workers.emplace_back(Server(*addr, stop.get_token()));
    }

    TINYIO_LOG(info, "echo server listening on {}:{} ({} thread{})", ip, port, threads,
               threads == 1 ? "" : "s");

    int sig = 0;
    sigwait(&sigmask, &sig);
    TINYIO_LOG(info, "received signal {}, shutting down", sig);

    stop.request_stop();
    workers.clear();
    return 0;
}
