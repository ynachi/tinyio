#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyio/fd.hpp"
#include "tinyio/logging.hpp"
#include "tinyio/net.hpp"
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

void HandleClient(tinyio::Runtime& rt, std::stop_token st, tinyio::UniqueFd fd) {
    const auto response = std::as_bytes(std::span{k_http_response});
    std::array<std::byte, 4096> buf;

    while (!st.stop_requested()) {
        auto recv = rt.Recv(fd, buf, 0, std::chrono::seconds(5));
        if (!recv || *recv == 0) {
            if (!recv && recv.error() != std::errc::operation_canceled &&
                recv.error() != std::errc::timed_out) {
                TINYIO_LOG(error, "failed to read from client: {}",
                           tinyio::ErrorMessage(recv.error()));
            }
            break;
        }

        auto sent = rt.Send(fd, response);
        if (!sent) {
            if (sent.error() != std::errc::operation_canceled) {
                TINYIO_LOG(error, "failed to send to the client: {}",
                           tinyio::ErrorMessage(sent.error()));
            }
            break;
        }
    }

    (void)rt.Close(std::move(fd));
}

void Server(tinyio::Runtime& rt, std::stop_token st, const tinyio::UniqueFd& listener) {
    while (!st.stop_requested()) {
        auto client = rt.Accept(listener);
        if (!client) {
            if (client.error() == std::errc::operation_canceled) {
                break;
            }
            TINYIO_LOG(error, "client accept error: {}", tinyio::ErrorMessage(client.error()));
            continue;
        }
        if (st.stop_requested()) {
            break;
        }

        if (!rt.Spawn([&rt, st, fd = std::move(*client)]() mutable {
                HandleClient(rt, st, std::move(fd));
            })) {
            TINYIO_LOG(warn, "max_fibers reached, dropping client");
        }
    }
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

    const auto addr = tinyio::SocketAddress::Parse(port, ip.c_str());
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

    // Construct disabled rings and listeners up front; each worker activates its ring in Run().
    std::deque<tinyio::Runtime> runtimes;
    std::vector<tinyio::UniqueFd> listeners;
    listeners.reserve(threads);
    for (std::uint16_t i = 0; i < threads; ++i) {
        auto listener = tinyio::TcpListen(*addr, 4096, true);
        if (!listener) {
            TINYIO_LOG(error, "failed to listen on '{}:{}': {}", addr->Ip(), addr->Port(),
                       tinyio::ErrorMessage(listener.error()));
            return 1;
        }
        listeners.push_back(std::move(*listener));
        runtimes.emplace_back(cfg);
    }

    std::stop_source stop;
    std::vector<std::jthread> workers;
    workers.reserve(threads);

    for (std::uint16_t i = 0; i < threads; ++i) {
        tinyio::Runtime& rt = runtimes[i];
        tinyio::UniqueFd& listener = listeners[i];
        std::stop_token st = stop.get_token();

        TINYIO_CHECK(rt.Spawn([&rt, &listener] {
            if (rt.WaitForStop()) {
                (void)rt.Cancel(listener);
            }
        }));
        TINYIO_CHECK(rt.Spawn([&rt, st, &listener] { Server(rt, st, listener); }));
        workers.emplace_back([&rt, st] { rt.Run(st); });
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
