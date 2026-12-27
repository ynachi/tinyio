#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <deque>
#include "argparse.hpp"
#include <csignal>
#include <thread>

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

    if (const auto addr = tinyio::SocketAddress::Parse(port, ip.c_str()); !addr) {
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

    // Construct disabled rings up front; each worker activates its ring in Run().
    std::deque<tinyio::Runtime> runtimes;
        for (std::uint16_t i = 0; i < threads; ++i) {
            runtimes.emplace_back(static_cast<tinyio::UringID>(i), cfg);
    }


    std::stop_source stop;
    std::vector<std::jthread> workers;
    workers.reserve(threads);

    for (std::uint16_t i = 0; i < threads; ++i) {
        tinyio::Runtime& rt = runtimes[i];
        std::stop_token st = stop.get_token();

        TINYIO_CHECK(rt.Spawn([&rt, st, ip, port] { Server(rt, st, ip, port); }));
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
