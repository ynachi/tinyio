//
// TCP ping-pong benchmark: one binary, server and client modes.
//
// The semantics mirror PhotonLibOS's net-perf (examples/perf/net-perf.cpp) so
// that one client can drive either server: the server echoes whatever it
// reads, the client writes a fixed-size buffer and waits for the same number
// of bytes back.
//
// Server: --workers N binds ports [port, port+N) and every worker accepts on
// its own port, the same layout net-perf uses, so a client that spreads its
// connections over port+worker works against both servers.
//
// Client: --server-workers tells it how many ports the server spans.
//
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "tinyio/tinyio.hpp"

#include "argparse.hpp"

namespace {
using Clock = std::chrono::steady_clock;

std::atomic_bool g_stop{false};
std::stop_source g_stop_source;

void on_signal(int) {
    g_stop.store(true, std::memory_order_relaxed);
    g_stop_source.request_stop();
}

struct Options {
    std::string mode = "server";
    std::string ip = "127.0.0.1";
    uint16_t port = 9527;
    uint16_t server_workers = 4;
    uint16_t client_threads = 4;
    uint16_t conns_per_thread = 16;
    std::size_t buf_size = 512;
    double seconds = 10.0;
};

struct ServerCounters {
    std::atomic<uint64_t> conns{0};
    std::atomic<uint64_t> ops{0};
    std::atomic<uint64_t> bytes{0};
};

struct ClientCounters {
    std::atomic<uint64_t> ops{0};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> rtt_ns{0};
};

ServerCounters g_server;
ClientCounters g_client;

bool send_all(tinyio::IO& fio, const tinyio::UniqueFd& fd, const void* data,
              std::size_t len) noexcept {
    const auto* ptr = static_cast<const std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = const_cast<std::byte*>(ptr), .iov_len = len};
        auto res = fio.Send(fd, std::span{&iov, 1});
        if (!res || *res == 0) {
            return false;
        }
        ptr += *res;
        len -= *res;
    }
    return true;
}

bool recv_exact(tinyio::IO& fio, const tinyio::UniqueFd& fd, void* data, std::size_t len) noexcept {
    auto* ptr = static_cast<std::byte*>(data);
    while (len > 0) {
        const iovec iov{.iov_base = ptr, .iov_len = len};
        auto res = fio.Recv(fd, std::span{&iov, 1});
        if (!res || *res == 0) {
            return false;
        }
        ptr += *res;
        len -= *res;
    }
    return true;
}

// One connection: read a chunk, send the same bytes back.
void echo_fiber(tinyio::IO& fio, tinyio::UniqueFd client, std::size_t buf_size) noexcept {
    std::vector<std::byte> buf(buf_size);

    while (!g_stop.load(std::memory_order_relaxed)) {
        // Read exactly buf_size bytes, then echo them back. This matches
        // photon's read(), which loops until its buffer is full, so both
        // servers move the same number of bytes per round trip.
        if (!recv_exact(fio, client, buf.data(), buf.size())) {
            return;
        }
        if (!send_all(fio, client, buf.data(), buf.size())) {
            return;
        }
        g_server.ops.fetch_add(1, std::memory_order_relaxed);
        g_server.bytes.fetch_add(buf_size, std::memory_order_relaxed);
    }
}

void server_worker(size_t index, const Options& opts) {
    tinyio::IoOptions io_opts;
    tinyio::IO io(static_cast<uint16_t>(index), io_opts);

    const uint16_t port = static_cast<uint16_t>(opts.port + index);
    auto listener = tinyio::TcpListener::Bind(port, "0.0.0.0", 4096);
    if (!listener) {
        std::cerr << "bind failed on port " << port << ": " << listener.error().Message() << '\n';
        return;
    }
    tinyio::UniqueFd server_fd = std::move(*listener);

    (void)io.Spawn([&opts, &server_fd](tinyio::IO& fio) noexcept {
        while (!g_stop.load(std::memory_order_relaxed)) {
            auto client = fio.Accept(server_fd);
            if (!client) {
                return;  // ECANCELED on shutdown
            }
            g_server.conns.fetch_add(1, std::memory_order_relaxed);
            (void)fio.Spawn([client = std::move(*client), &opts](tinyio::IO& nio) mutable noexcept {
                echo_fiber(nio, std::move(client), opts.buf_size);
            });
        }
    });

    io.Run(g_stop_source.get_token());
}

void client_conn(tinyio::IO& fio, const Options& opts, size_t conn_index,
                 Clock::time_point deadline) noexcept {
    const uint16_t port = static_cast<uint16_t>(opts.port + (conn_index % opts.server_workers));

    auto addr = tinyio::SocketAddress::V4(port, opts.ip.c_str());
    if (!addr) {
        g_client.errors.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const int raw_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (raw_fd < 0) {
        g_client.errors.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    tinyio::UniqueFd sock{raw_fd};

    const int one = 1;
    (void)::setsockopt(raw_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    if (!fio.Connect(sock, *addr)) {
        g_client.errors.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    std::vector<std::byte> tx(opts.buf_size, std::byte{0x78});
    std::vector<std::byte> rx(opts.buf_size);

    while (Clock::now() < deadline) {
        const auto start = Clock::now();

        if (!send_all(fio, sock, tx.data(), tx.size())) {
            g_client.errors.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // The server echoes exactly buf_size bytes; a read may still come
        // back split across segments, so read the full buffer.
        if (!recv_exact(fio, sock, rx.data(), rx.size())) {
            g_client.errors.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        const auto end = Clock::now();
        g_client.ops.fetch_add(1, std::memory_order_relaxed);
        g_client.bytes.fetch_add(opts.buf_size, std::memory_order_relaxed);
        g_client.rtt_ns.fetch_add(
            static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()),
            std::memory_order_relaxed);
    }

    (void)fio.Close(std::move(sock));
}

void client_thread(const Options& opts, size_t thread_index, Clock::time_point start,
                   Clock::time_point deadline) {
    tinyio::IoOptions io_opts;
    tinyio::IO io(static_cast<uint16_t>(thread_index), io_opts);

    while (Clock::now() < start) {
        std::this_thread::yield();
    }

    for (size_t c = 0; c < opts.conns_per_thread; ++c) {
        const size_t conn_index = thread_index * opts.conns_per_thread + c;
        (void)io.Spawn([&opts, conn_index, deadline](tinyio::IO& nio) noexcept {
            client_conn(nio, opts, conn_index, deadline);
        });
    }

    io.RunUntilDone();
}
}  // namespace

int main(int argc, char** argv) {
    try {
        Options opts;
        argparse::ArgParser args("TCP ping-pong benchmark (server and client).");
        args.Option("mode", opts.mode, "server or client")
            .Option("ip", opts.ip, "server address (client mode)")
            .Option("port", opts.port, "base port; worker i binds port+i")
            .Option("server-workers", opts.server_workers, "server worker threads")
            .Option("client-threads", opts.client_threads, "client threads")
            .Option("conns-per-thread", opts.conns_per_thread, "connections per client thread")
            .Option("buf-size", opts.buf_size, "bytes per round trip")
            .Option("seconds", opts.seconds, "client duration in seconds");
        if (auto exit_code = args.Parse(argc, argv)) {
            return *exit_code;
        }
        if (opts.mode != "server" && opts.mode != "client") {
            throw std::invalid_argument("mode must be server or client");
        }
        if (opts.buf_size == 0 || opts.seconds <= 0.0) {
            throw std::invalid_argument("buf-size and seconds must be positive");
        }

        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        std::signal(SIGPIPE, SIG_IGN);

        if (opts.mode == "server") {
            std::cout << "tinyio_tcp_bench server port=" << opts.port
                      << " workers=" << opts.server_workers << " buf_size=" << opts.buf_size
                      << '\n';
            std::vector<std::thread> threads;
            for (size_t i = 0; i < opts.server_workers; ++i) {
                threads.emplace_back([i, &opts] { server_worker(i, opts); });
            }
            for (auto& t : threads) {
                t.join();
            }
            std::cout << "server ops=" << g_server.ops.load() << " bytes=" << g_server.bytes.load()
                      << " conns=" << g_server.conns.load() << '\n';
            return 0;
        }

        const auto start = Clock::now() + std::chrono::milliseconds(300);
        const auto deadline = start + std::chrono::duration_cast<Clock::duration>(
                                          std::chrono::duration<double>(opts.seconds));
        const auto begin = Clock::now();

        std::vector<std::thread> threads;
        for (size_t i = 0; i < opts.client_threads; ++i) {
            threads.emplace_back(
                [i, &opts, start, deadline] { client_thread(opts, i, start, deadline); });
        }
        for (auto& t : threads) {
            t.join();
        }

        const double elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
        const uint64_t ops = g_client.ops.load();
        const uint64_t bytes = g_client.bytes.load();
        const uint64_t errors = g_client.errors.load();
        const double rtt_us =
            ops ? static_cast<double>(g_client.rtt_ns.load()) / static_cast<double>(ops) / 1000.0
                : 0.0;

        std::cout << "ops=" << ops << " errors=" << errors << " elapsed=" << elapsed
                  << " ops_per_sec=" << (static_cast<double>(ops) / elapsed)
                  << " MiB_per_sec=" << (static_cast<double>(bytes) / (1024.0 * 1024.0) / elapsed)
                  << " rtt_us=" << rtt_us << '\n';
        return errors ? 1 : 0;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}
